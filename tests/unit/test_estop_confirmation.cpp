// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_emergency_stop.h"
#include "ui_lock_screen.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_toast_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_start_phase.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"

#include <lvgl.h>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// The E-Stop confirmation cycle: first press asks, second press confirms,
//        and a dialog dismissed any other way never leaves the button dead.
//        The lock screen's E-Stop has no dialog and fires only on a full hold (#2258).
//
// The navbar E-Stop stays above modal backdrops, so it can be pressed again while
// its own confirmation is up. The dialog handle must clear itself when the dialog
// object is freed, or a backdrop tap leaves it set and every later press reads as
// "already visible" (#1795).

namespace {

using Access = EmergencyStopOverlayTestAccess;

/// Counts stop requests and never answers them, so no recovery dialog follows.
class CountingApi : public MoonrakerAPIMock {
  public:
    using MoonrakerAPIMock::MoonrakerAPIMock;

    void emergency_stop(SuccessCallback, ErrorCallback) override {
        ++stop_requests;
    }

    int stop_requests = 0;
};

class EstopConfirmationFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    CountingApi counting_api{client, state()};
    EmergencyStopOverlay& estop = EmergencyStopOverlay::instance();

    EstopConfirmationFixture() {
        estop.init(state(), &counting_api);
        estop.create();
        estop.set_require_confirmation(true);
        settle();
    }

    ~EstopConfirmationFixture() override {
        estop.set_require_confirmation(false);
        Access::reset_recovery_reason(estop);
        Access::reset_dependencies(estop);
        settle();
    }

    void settle() {
        process_lvgl(20);
        helix::ui::UpdateQueue::instance().drain();
    }

    void press() {
        Access::handle_click(estop);
        settle();
    }

    bool dialog_up() const {
        return Access::confirmation_dialog(estop) != nullptr;
    }
};

} // namespace

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: cancel sends nothing and the next press starts the cycle again",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    Access::estop_dialog_cancel_clicked();
    settle();

    CHECK(counting_api.stop_requests == 0);
    CHECK_FALSE(dialog_up());

    press();
    CHECK(dialog_up());
    CHECK(counting_api.stop_requests == 0);
}

TEST_CASE_METHOD(EstopConfirmationFixture, "E-Stop: the confirm button stops once and closes",
                 "[estop][confirmation]") {
    press();
    REQUIRE(dialog_up());

    Access::estop_dialog_confirm_clicked();
    settle();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: with confirmation off a press stops at once and shows no dialog",
                 "[estop][confirmation]") {
    estop.set_require_confirmation(false);

    press();

    CHECK(counting_api.stop_requests == 1);
    CHECK_FALSE(dialog_up());
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "E-Stop: a recovery dialog dismissed by hand does not block the next one",
                 "[estop][confirmation][recovery]") {
    REQUIRE(Access::show_recovery_for_main(estop, RecoveryReason::DISCONNECTED));
    settle();
    REQUIRE(Access::recovery_dialog(estop) != nullptr);

    helix::ui::modal_hide(Access::recovery_dialog(estop));
    settle();
    REQUIRE(Access::recovery_dialog(estop) == nullptr);

    Access::reset_recovery_reason(estop);
    REQUIRE(Access::show_recovery_for_main(estop, RecoveryReason::DISCONNECTED));
    settle();

    CHECK(Access::recovery_dialog(estop) != nullptr);
}

namespace {

/// The lock screen up during a print, with a finger on its E-Stop.
struct LockEstopFixture : EstopConfirmationFixture {
    LockEstopFixture() {
        auto& lock = helix::ui::LockScreenOverlay::instance();
        lock.hide();
        process_lvgl(20);
        visible_ = lv_xml_get_subject(nullptr, "estop_visible");
        REQUIRE(visible_ != nullptr);
        saved_visible_ = lv_subject_get_int(visible_);
        lv_subject_set_int(visible_, 1);
        lv_subject_set_int(lv_xml_get_subject(nullptr, "machine_held"), 1);
        lock.show();
        REQUIRE(lock.is_visible());
        UITest::init(test_screen());

        lv_obj_t* fab = lv_obj_find_by_name(lv_layer_top(), "estop_fab");
        REQUIRE(fab != nullptr);
        lv_obj_update_layout(lv_layer_top());
        REQUIRE_FALSE(lv_obj_is_hidden(lv_obj_get_parent(lv_obj_get_parent(fab))));
        lv_area_t a;
        lv_obj_get_coords(fab, &a);
        x_ = (a.x1 + a.x2) / 2;
        y_ = (a.y1 + a.y2) / 2;
    }
    ~LockEstopFixture() override {
        UITest::cleanup();
        helix::ui::LockScreenOverlay::instance().hide();
        process_lvgl(20);
        lv_subject_set_int(visible_, saved_visible_);
        lv_subject_set_int(lv_xml_get_subject(nullptr, "machine_held"), 0);
        helix::ui::UpdateQueue::instance().drain();
    }

    /// Finger down on the E-Stop; the press is read at once.
    void press() {
        REQUIRE(UITest::press_at(x_, y_));
        held_ms_ = 50; // press_at() keeps the finger down this long
    }
    /// Keeps the finger still until @p ms after the press, then lets LVGL read it.
    void hold_until(uint32_t ms) {
        REQUIRE(ms >= held_ms_);
        lv_tick_inc(ms - held_ms_);
        REQUIRE(UITest::move_to(x_, y_));
        held_ms_ = ms + 50;
        helix::ui::UpdateQueue::instance().drain();
    }
    void release() {
        REQUIRE(UITest::release());
        helix::ui::UpdateQueue::instance().drain();
    }
    static int fill() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "lock_estop_hold_progress"));
    }

    lv_subject_t* visible_ = nullptr;
    int saved_visible_ = 0;
    int32_t x_ = 0;
    int32_t y_ = 0;
    uint32_t held_ms_ = 0;
};

constexpr uint32_t kHoldMs = EmergencyStopOverlay::kLockEstopHoldMs;

} // namespace

TEST_CASE_METHOD(LockEstopFixture, "letting go of the lock screen E-Stop mid-hold empties the fill",
                 "[estop][confirmation][2258]") {
    press();
    hold_until(kHoldMs * 3 / 4);
    REQUIRE(fill() == 75);
    release();
    CHECK(fill() == 0);

    // The next press starts over rather than finishing the earlier hold.
    press();
    hold_until(kHoldMs / 2);
    CHECK(fill() == 50);
    CHECK(counting_api.stop_requests == 0);
    release();
}

TEST_CASE_METHOD(LockEstopFixture, "a lock screen E-Stop hold the print outlives stops nothing",
                 "[estop][confirmation][2258]") {
    press();
    hold_until(kHoldMs / 2);
    REQUIRE(fill() == 50);

    // The job ends with the finger still down: the button hides, the press goes on.
    lv_subject_set_int(visible_, 0);
    hold_until(kHoldMs + 500);
    CHECK(counting_api.stop_requests == 0);
    CHECK(fill() == 0);
    release();
}

TEST_CASE_METHOD(EstopConfirmationFixture,
                 "a second tap on the navbar E-Stop over its own confirmation stops",
                 "[estop][confirmation][modal_covers_navbar]") {
    lv_subject_t* visible = lv_xml_get_subject(nullptr, "estop_visible");
    REQUIRE(visible != nullptr);
    const int saved = lv_subject_get_int(visible);
    lv_obj_t* navbar =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navigation_bar", nullptr));
    REQUIRE(navbar != nullptr);
    NavigationManager::instance().wire_events(navbar);
    lv_obj_t* estop = NavigationManager::instance().navbar_estop();
    REQUIRE(estop != nullptr);
    lv_subject_set_int(visible, 1);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_update_layout(test_screen());

    lv_area_t button;
    lv_obj_get_coords(estop, &button);
    lv_point_t spot{(button.x1 + button.x2) / 2, (button.y1 + button.y2) / 2};
    // What a finger at the E-Stop's spot reaches, given whatever is on top.
    auto tap = [&] {
        lv_obj_t* hit = lv_indev_search_obj(test_screen(), &spot);
        REQUIRE(hit != nullptr);
        lv_obj_send_event(hit, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        return hit;
    };

    CHECK(tap() == estop);
    REQUIRE(dialog_up());
    REQUIRE(counting_api.stop_requests == 0);

    CHECK(tap() == estop);
    CHECK(counting_api.stop_requests == 1);

    lv_subject_set_int(visible, saved);
    helix::ui::UpdateQueue::instance().drain();
}

// EmergencyStopOverlay is a process singleton and the PrinterState it observes is not: a soft
// restart rebuilds the subjects. Its observer guards need get_subjects_lifetime(), or their reset
// frees observer nodes lv_subject_deinit() already freed (THREADING.md section 5).

namespace {

/// Canary proving the rebuilt subject's observer list is still intact after the
/// estop guards reset. Its node is the only one legitimately on that list.
int g_sentinel_fires = 0;

void sentinel_cb(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    ++g_sentinel_fires;
}

/// Push a value the subject is not already holding, lv_subject_set_int()
/// short-circuits on an unchanged value and would notify nobody.
void poke(lv_subject_t* subject) {
    lv_subject_set_int(subject, lv_subject_get_int(subject) == 0 ? 1 : 0);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "EmergencyStopOverlay observers survive a PrinterState deinit cycle",
                 "[recovery][threading][lifetime]") {
    auto& estop = EmergencyStopOverlay::instance();

    estop.init(state(), api());
    estop.create();

    lv_subject_t* klippy = state().network_state().get_klippy_state_subject();
    REQUIRE(klippy != nullptr);

    // The soft-restart shape: every observer node create() registered is freed.
    state().deinit_subjects();
    state().init_subjects(true);

    // Unlinking the freed nodes from the rebuilt list would take the sentinel with them.
    g_sentinel_fires = 0;
    lv_observer_t* sentinel = lv_subject_add_observer(klippy, sentinel_cb, nullptr);
    REQUIRE(sentinel != nullptr);
    REQUIRE(g_sentinel_fires == 1); // observers fire once on subscribe

    estop.deinit_subjects();

    poke(klippy);
    CHECK(g_sentinel_fires == 2);
    poke(klippy);
    CHECK(g_sentinel_fires == 3);

    lv_observer_delete(sentinel);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "deinit_subjects disarms the recovery re-check timer",
                 "[recovery][threading][lifetime]") {
    // deinit_subjects() is what runs on a soft restart, with the process carrying on: a re-check
    // timer left armed fires against the next session, writing freed subjects.
    auto& estop = EmergencyStopOverlay::instance();
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop);
    Access::reset_pending_recovery_reason(estop);

    estop.init(state(), api());

    estop.suppress_recovery_dialog(50);
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(Access::pending_recovery_reason(estop) == RecoveryReason::SHUTDOWN);
    REQUIRE(Access::recheck_timer_armed(estop));

    estop.deinit_subjects();

    // Asserted before any pump: an armed timer would crash in the pump.
    REQUIRE_FALSE(Access::recheck_timer_armed(estop));
    REQUIRE(Access::pending_recovery_reason(estop) == RecoveryReason::NONE);

    process_lvgl(200);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(Access::recovery_reason(estop) == RecoveryReason::NONE);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") == nullptr);

    Access::reset_suppression(estop);
}

// A shutdown that lands inside a suppression window is latched, and a re-check surfaces it when
// the window ends (#1345). A klippy READY clears the latch: what it held no longer exists.

namespace {

/// How many recovery dialogs are up on the active screen.
int recovery_cards() {
    int count = 0;
    lv_obj_tree_walk(
        lv_screen_active(),
        [](lv_obj_t* obj, void* user) {
            const char* name = lv_obj_get_name(obj);
            if (name && std::string(name) == "klipper_recovery_card") {
                ++*static_cast<int*>(user);
            }
            return LV_OBJ_TREE_WALK_NEXT;
        },
        &count);
    return count;
}

/// A printer that was READY, with the recovery dialog's Restart Klipper in flight.
void restart_from_ready(EmergencyStopOverlay& estop, helix::PrinterState& state) {
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop);
    Access::reset_pending_recovery_reason(estop);
    Access::set_restart_in_progress(estop, false);
    estop.create();
    // Burns the observer's first-fire skip on a state that shows nothing.
    state.set_klippy_state_sync(helix::KlippyState::READY);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(recovery_cards() == 0);
    Access::set_restart_in_progress(estop, true);
}

void tear_down(EmergencyStopOverlay& estop) {
    estop.deinit_subjects();
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop);
    Access::reset_pending_recovery_reason(estop);
    Access::set_restart_in_progress(estop, false);
    helix::ui::UpdateQueue::instance().drain();
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A restart ending in ERROR shows the dialog, in READY none",
                 "[recovery][restart_in_flight]") {
    // Klipper reports ERROR only from a failed startup, whose STARTUP may never be published, so
    // ERROR ends the restart and the dialog shows without waiting out the window.
    const bool fails = GENERATE(true, false);
    CAPTURE(fails);
    auto& estop = EmergencyStopOverlay::instance();
    estop.init(state(), api());
    restart_from_ready(estop, state());
    const auto publish = [&](helix::KlippyState k) {
        state().set_klippy_state_sync(k);
        process_lvgl(20);
        helix::ui::UpdateQueue::instance().drain();
    };

    if (fails) {
        state().apply_klippy_status(json{{"state", "error"}, {"state_message", "Config error"}});
        process_lvgl(20);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(Access::recovery_reason(estop) == RecoveryReason::ERROR);
        CHECK(recovery_cards() == 1);
    } else {
        // The shutdown a restart passes on its way down, then Klipper is back.
        publish(helix::KlippyState::SHUTDOWN);
        publish(helix::KlippyState::READY);
    }

    // Nothing is left behind to raise a (second) dialog.
    lv_tick_inc(recovery_suppression::kRestartFlagTimeout);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(Access::recovery_reason(estop) == (fails ? RecoveryReason::ERROR : RecoveryReason::NONE));
    CHECK(recovery_cards() == (fails ? 1 : 0));

    tear_down(estop);
}

// The contextual E-Stop is up from the moment the machine starts moving, which a host-side
// pre-print block does before Moonraker reports a print.

using json = nlohmann::json;

namespace {

struct EstopVisibilityFixture : public LVGLUITestFixture {
    EstopVisibilityFixture() {
        auto& estop = EmergencyStopOverlay::instance();
        estop.init(state(), api());
        estop.create();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    void report_job_state(const char* wire) {
        state().update_from_status(json{{"print_stats", {{"state", wire}}}});
        drain();
    }

    void set_phase(helix::PrintStartPhase phase) {
        state().print_state().set_print_start_state(phase, "", 0);
        drain();
    }

    int visible() {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "estop_visible");
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
};

} // namespace

TEST_CASE_METHOD(EstopVisibilityFixture, "estop is visible while a job or pre-print block has it",
                 "[recovery][estop][preparing]") {
    using Phase = helix::PrintStartPhase;
    report_job_state("standby");
    CHECK(visible() == 0);

    // "Always show E-Stop" keeps it up when idle, grayed out only while no job holds the machine.
    auto* button = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navbar_estop", nullptr));
    REQUIRE(button != nullptr);
    auto& safety = helix::SafetySettingsManager::instance();
    safety.set_estop_always_visible(true);
    drain();
    CHECK(visible() == 1);
    CHECK(lv_obj_has_state(button, LV_STATE_DISABLED)); // no printer connected
    report_job_state("printing");
    CHECK(visible() == 1);
    CHECK_FALSE(lv_obj_has_state(button, LV_STATE_DISABLED));
    report_job_state("standby");
    safety.set_estop_always_visible(false);
    drain();
    CHECK(visible() == 0);

    // A host-side block homes and probes while print_stats has not mentioned a job.
    set_phase(Phase::BED_MESH);
    CHECK(visible() == 1);
    set_phase(Phase::IDLE); // abandoned
    CHECK(visible() == 0);

    // print_stats holds the previous job's terminal state for the whole block.
    report_job_state("complete");
    set_phase(Phase::HOMING);
    CHECK(visible() == 1);
    set_phase(Phase::IDLE);

    // No blink across the hand-off from block into print.
    report_job_state("standby");
    set_phase(Phase::BED_MESH);
    CHECK(visible() == 1);
    report_job_state("printing");
    CHECK(visible() == 1);
    set_phase(Phase::IDLE);
    CHECK(visible() == 1);
    report_job_state("paused");
    CHECK(visible() == 1);
    report_job_state("complete");
    CHECK(visible() == 0);
}

TEST_CASE_METHOD(EstopVisibilityFixture,
                 "estop is visible while the app runs a machine-moving script with no job",
                 "[recovery][estop][preparing][pa_tuner][machine_busy]") {
    // A tuner's PRINT_START runs as a console script: the machine homes and
    // heats while print_stats still reads standby.
    report_job_state("standby");
    REQUIRE(visible() == 0);
    {
        helix::MachineBusyToken busy;
        busy.acquire();
        CHECK(visible() == 1);

        // The script ending into a print keeps the button up across the hand-off.
        report_job_state("printing");
        busy.reset();
        CHECK(visible() == 1);
        report_job_state("standby");
        CHECK(visible() == 0);

        busy.acquire();
        CHECK(visible() == 1);
    }
    // Destroying the token (the flow closing) releases it.
    CHECK(visible() == 0);
}

// A READY that ends a restart whose flow suppressed the recovery dialog toasts directly, since
// there is no dialog to dismiss; a READY with nothing expected stays quiet.

using helix::KlippyState;
using helix::ui::UpdateQueue;

namespace {

class ReadyToastFixture : public XMLTestFixture {
  public:
    ReadyToastFixture() {
        ToastManager::instance().init();
        auto& estop = EmergencyStopOverlay::instance();
        estop.init(state(), &api());
        estop.init_subjects();
        estop.create(); // subscribes the klippy_state observer

        // Park klippy in SHUTDOWN with the dialog suppressed: the first-fire skip is burned and no
        // dialog is up, so the READY below takes the toast path.
        estop.suppress_recovery_dialog(recovery_suppression::LONG);
        state().set_klippy_state_sync(KlippyState::SHUTDOWN);
        settle();
        settle();
        EmergencyStopOverlayTestAccess::reset_suppression(estop);
    }

    ~ReadyToastFixture() override {
        auto& estop = EmergencyStopOverlay::instance();
        EmergencyStopOverlayTestAccess::reset_suppression(estop);
        EmergencyStopOverlayTestAccess::set_restart_in_progress(estop, false);
        estop.deinit_subjects();
        helix::ui::set_test_toast_hook(nullptr);
        UpdateQueue::instance().drain();
    }

    // The READY branch hops through async_call, so a single drain leaves the toast in flight.
    void settle() {
        UpdateQueue::instance().drain_until_empty(16);
    }

    struct Shown {
        ToastSeverity severity;
        std::string message;
    };
    std::vector<Shown> shown;

    /// Drive one klippy READY transition with every toast routed into `shown`.
    void go_ready() {
        helix::ui::set_test_toast_hook([this](ToastSeverity severity, const std::string& message,
                                              uint32_t) { shown.push_back({severity, message}); });
        state().set_klippy_state_sync(KlippyState::READY);
        settle();
        settle(); // the READY branch hops through async_call before toasting
        helix::ui::set_test_toast_hook(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(ReadyToastFixture,
                 "A READY ending an expected restart announces the printer ready",
                 "[recovery][readytoast]") {
    auto& estop = EmergencyStopOverlay::instance();
    const bool suppressed = GENERATE(true, false);
    CAPTURE(suppressed);
    if (suppressed) {
        estop.suppress_recovery_dialog(recovery_suppression::LONG); // SAVE_CONFIG and the like
    } else {
        EmergencyStopOverlayTestAccess::set_restart_in_progress(estop,
                                                                true); // the dialog's Restart
    }
    go_ready();

    REQUIRE(shown.size() == 1);
    CHECK(shown[0].severity == ToastSeverity::SUCCESS);
    CHECK_FALSE(shown[0].message.empty());
}

TEST_CASE_METHOD(ReadyToastFixture, "A plain READY with nothing expected stays silent",
                 "[recovery][readytoast]") {
    // The first READY at app start.
    go_ready();

    CHECK(shown.empty());
}
