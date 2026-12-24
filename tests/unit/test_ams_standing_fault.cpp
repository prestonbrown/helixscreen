// SPDX-License-Identifier: GPL-3.0-or-later

// A filament fault standing while the print is paused raises its dialog once,
// whichever of the two came first, and says what the `!!` line said rather than
// a message AFC queued long before. Fixture: a Voron with four AFC lanes whose
// load of lane3 stopped short of the toolhead sensor, while AFC.message still
// held a moonraker error from 40 minutes earlier.

#include "ui_ams_loading_error_modal.h"
#include "ui_panel_ams.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_afc.h"
#include "ams_backend_mock.h"
#include "ams_error_bridge.h"
#include "ams_fault_event.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "fault_surface_correlation.h"
#include "print_stop_reason.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "test_helpers/afc_test_access.h"

#include <chrono>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

const std::string kBangResponse =
    "!! lane3 filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH\n"
    "||=====||====||==>--||\n"
    "TRG   LOAD   HUB   TOOL\n"
    "To resolve set lane loaded with SET_LANE_LOADED LANE=lane3 macro. Manually move filament "
    "with LANE_MOVE macro.";
const std::string kLane3Fault =
    "lane3 filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH";
const std::string kStaleMessage = "Hub not clear when trying to load, CHECK FILAMENT PATH";

/// A backend whose standing fault carries AFC.message's stale text.
class StaleFaultBackend : public AmsBackendMock {
  public:
    explicit StaleFaultBackend(int slots) : AmsBackendMock(slots) {}
    void set_fault(bool on) {
        fault_ = on;
    }
    std::optional<ErrorEvent> current_error() const override {
        if (!fault_) {
            return std::nullopt;
        }
        return make_ams_fault_event(ErrorSource::AFC, "Filament System Error", kStaleMessage,
                                    {{"Resume", "RESUME", "afc::resume", "primary"}});
    }

  private:
    bool fault_ = false;
};

void pump(LVGLUITestFixture& fx) {
    helix::ui::UpdateQueue::instance().drain();
    fx.process_lvgl(20);
}

/// Pause the print with the tracker's stop reason, the first line of the `!!`
/// response. The reason settles first, so only the pause can raise the fault.
void pause_with_bang(LVGLUITestFixture& fx) {
    fx.state().print_state().set_print_stop_reason(gcode_error_reason_text(kBangResponse));
    pump(fx);
    test::set_wire_state(fx.state(), PrintJobState::PAUSED);
    pump(fx);
}

StaleFaultBackend* install(LVGLUITestFixture& fx) {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    ams.set_action(AmsAction::IDLE);
    test::set_wire_state(fx.state(), PrintJobState::PRINTING);
    fx.state().print_state().set_print_stop_reason("");
    auto backend = std::make_unique<StaleFaultBackend>(4);
    auto* raw = backend.get();
    ams.set_backend(std::move(backend));
    pump(fx);
    return raw;
}

void uninstall(LVGLUITestFixture& fx) {
    AmsState::instance().set_action(AmsAction::IDLE);
    test::set_wire_state(fx.state(), PrintJobState::STANDBY);
    fx.state().print_state().set_print_stop_reason("");
    pump(fx);
    AmsState::instance().set_backend(nullptr);
    fault_surface_correlation::clear_for_test();
}

lv_obj_t* find_on_screen(const char* name) {
    for (lv_obj_t* root : {lv_screen_active(), lv_layer_top()}) {
        if (lv_obj_t* obj = lv_obj_find_by_name(root, name)) {
            return obj;
        }
    }
    return nullptr;
}

} // namespace

namespace helix {

class AfcStandingFaultHelper : public AmsBackendAfc {
  public:
    ~AfcStandingFaultHelper() override {
        helix::ui::UpdateQueue::instance().drain();
    }
    AfcStandingFaultHelper() : AmsBackendAfc(nullptr, nullptr) {
        std::vector<std::string> names{"lane1", "lane2", "lane3", "lane4"};
        AfcTestAccess::initialize_slots(*this, names);
    }
    void feed_afc(const nlohmann::json& afc) {
        nlohmann::json params;
        params["AFC"] = afc;
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }
    /// AFC standing in an error, its message the stale moonraker one.
    void feed_stale_error() {
        feed_afc({{"error_state", true},
                  {"current_state", "Error"},
                  {"message", {{"message", kStaleMessage}, {"type", "error"}}}});
    }
};

} // namespace helix

namespace {

/// An AFC backend in AmsState, idle, with no `!!` line or stop reason yet.
AfcStandingFaultHelper* install_afc(LVGLUITestFixture& fx, PrintJobState job) {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    ams.set_action(AmsAction::IDLE);
    test::set_wire_state(fx.state(), job);
    fx.state().print_state().set_print_stop_reason("");
    fx.state().print_state().set_last_gcode_error("", 0.0);
    auto afc = std::make_unique<AfcStandingFaultHelper>();
    auto* raw = afc.get();
    ams.set_backend(std::move(afc));
    pump(fx);
    return raw;
}

/// The loading-error dialog's text, empty with no dialog up.
std::string shown_message() {
    lv_obj_t* message = find_on_screen("error_message");
    return message ? std::string(lv_label_get_text(message)) : std::string();
}

} // namespace

// The detail: the `!!` line, not AFC.message

TEST_CASE("AFC current_error_with_cause tells the fault by the bang line",
          "[ams-standing-fault][afc]") {
    AfcStandingFaultHelper afc;
    afc.feed_stale_error();

    const auto ev = afc.current_error_with_cause(gcode_error_reason_text(kBangResponse));
    REQUIRE(ev.has_value());
    CHECK(ev->detail == kLane3Fault);
    // A failed load leaves no lane loaded; the fault names lane3.
    bool ejects_lane3 = false;
    for (const auto& a : ev->recovery_actions) {
        ejects_lane3 |= a.gcode == "LANE_UNLOAD LANE=lane3";
    }
    CHECK(ejects_lane3);

    SECTION("with no cause it is current_error()") {
        const auto plain = afc.current_error_with_cause("");
        REQUIRE(plain.has_value());
        CHECK(plain->detail == kStaleMessage);
    }
    SECTION("no error_state, no fault") {
        afc.feed_afc({{"error_state", false}, {"current_state", "Idle"}});
        CHECK_FALSE(afc.current_error_with_cause(kLane3Fault).has_value());
    }
}

// Desktop: AmsErrorBridge raises the recovery modal

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsErrorBridge keeps the `!!` text when the ERROR edge follows the raise",
                 "[ams-standing-fault][ams-bridge]") {
    auto* backend = install(*this);
    backend->set_fault(true);
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    AmsErrorBridge bridge(presenter);
    bridge.start();
    // error_state stands, the action not yet ERROR: the pause raises it.
    pause_with_bang(*this);
    REQUIRE(presenter.is_visible());
    REQUIRE(RecoveryModalPresenterTestAccess::shown_detail(presenter) == kLane3Fault);
    RecoveryModalPresenterTestAccess::user_dismiss(presenter);
    pump(*this);
    REQUIRE_FALSE(presenter.is_visible());

    // The edge opens a new episode and presents the fault, still explained by the
    // pause. The backend's detail holds across the edge, so only the edge presents.
    AmsState::instance().set_action_detail("Loading lane3");
    pump(*this);
    AmsState::instance().set_action(AmsAction::ERROR);
    pump(*this);
    CHECK(presenter.is_visible());
    CHECK(RecoveryModalPresenterTestAccess::shown_detail(presenter) == kLane3Fault);

    AmsState::instance().set_action_detail("");
    uninstall(*this);
}

// Firmware: the AMS loading-error dialog, AMS panel closed

TEST_CASE_METHOD(LVGLUITestFixture, "AmsStandingFaultDialog opens without the AMS panel",
                 "[ams-standing-fault][ams]") {
    auto* backend = install(*this);
    const AmsPanel* panel_before = get_existing_ams_panel();

    helix::ui::AmsStandingFaultDialog dialog(state());
    backend->set_fault(true);
    AmsState::instance().set_action(AmsAction::ERROR);
    pump(*this);
    CHECK_FALSE(dialog.is_visible());

    pause_with_bang(*this);
    REQUIRE(dialog.is_visible());
    CHECK(shown_message() == kLane3Fault);
    // Raised without building the AMS panel.
    CHECK(get_existing_ams_panel() == panel_before);

    SECTION("a resume takes it down") {
        test::set_wire_state(state(), PrintJobState::PRINTING);
        pump(*this);
        CHECK_FALSE(dialog.is_visible());
    }
    SECTION("closed, the same fault stays down") {
        lv_obj_t* close = find_on_screen("btn_secondary");
        REQUIRE(close != nullptr);
        lv_obj_send_event(close, LV_EVENT_CLICKED, nullptr);
        pump(*this);
        REQUIRE_FALSE(dialog.is_visible());
        // The mock's fault outlives clear_fault(), so only the trigger decides.
        lv_subject_notify(state().print_state().get_print_state_enum_subject());
        pump(*this);
        CHECK_FALSE(dialog.is_visible());
    }

    uninstall(*this);
    pump(*this);
}

namespace {
double wall_now() {
    using namespace std::chrono;
    return duration<double>(system_clock::now().time_since_epoch()).count();
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "AmsStandingFaultDialog raises a fault outside a print",
                 "[ams-standing-fault][ams]") {
    auto* backend = install(*this);
    test::set_wire_state(state(), PrintJobState::STANDBY);
    state().print_state().set_last_gcode_error(kLane3Fault, wall_now());
    pump(*this);
    const AmsPanel* panel_before = get_existing_ams_panel();

    helix::ui::AmsStandingFaultDialog dialog(state());
    pump(*this);
    REQUIRE_FALSE(dialog.is_visible());

    backend->set_fault(true);
    AmsState::instance().set_action(AmsAction::ERROR);
    pump(*this);
    REQUIRE(dialog.is_visible());
    CHECK(shown_message() == kLane3Fault);
    CHECK(get_existing_ams_panel() == panel_before);

    state().print_state().set_last_gcode_error("", 0.0);
    uninstall(*this);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsStandingFaultDialog keeps the `!!` text while the fault's detail changes",
                 "[ams-standing-fault][ams]") {
    auto* backend = install(*this);
    test::set_wire_state(state(), PrintJobState::STANDBY);
    state().print_state().set_last_gcode_error(kLane3Fault, wall_now());
    pump(*this);

    helix::ui::AmsStandingFaultDialog dialog(state());
    backend->set_fault(true);
    AmsState::instance().set_action(AmsAction::ERROR);
    pump(*this);
    REQUIRE(dialog.is_visible());
    REQUIRE(shown_message() == kLane3Fault);
    lv_obj_t* message = find_on_screen("error_message");

    // The `!!` line ages out of its window and leaves AFC.message's stale text.
    state().print_state().set_last_gcode_error(kLane3Fault, wall_now() - 60.0);
    lv_subject_notify(AmsState::instance().get_ams_action_subject());
    pump(*this);
    REQUIRE(dialog.is_visible());
    CHECK(find_on_screen("error_message") == message);
    CHECK(std::string(lv_label_get_text(message)) == kLane3Fault);

    // A pause whose reason is another text is still this fault.
    test::set_wire_state(state(), PrintJobState::PAUSED);
    state().print_state().set_print_stop_reason("Quad gantry level failed");
    pump(*this);
    REQUIRE(dialog.is_visible());
    CHECK(find_on_screen("error_message") == message);
    CHECK(std::string(lv_label_get_text(message)) == kLane3Fault);

    state().print_state().set_last_gcode_error("", 0.0);
    uninstall(*this);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AmsStandingFaultDialog takes the cause that arrives after the fault",
                 "[ams-standing-fault][ams]") {
    auto* backend = install(*this);
    test::set_wire_state(state(), PrintJobState::STANDBY);
    state().print_state().set_last_gcode_error("", 0.0);
    pump(*this);

    helix::ui::AmsStandingFaultDialog dialog(state());
    backend->set_fault(true);
    AmsState::instance().set_action(AmsAction::ERROR);
    pump(*this);
    REQUIRE(dialog.is_visible());
    REQUIRE(shown_message() == kStaleMessage);

    state().print_state().set_last_gcode_error(kLane3Fault, wall_now());
    lv_subject_notify(AmsState::instance().get_ams_action_subject());
    pump(*this);
    REQUIRE(dialog.is_visible());
    CHECK(shown_message() == kLane3Fault);

    state().print_state().set_last_gcode_error("", 0.0);
    uninstall(*this);
}

// AmsState holds the cause; the sidebar shows it

namespace {

std::string sidebar_detail() {
    return lv_subject_get_string(AmsState::instance().get_ams_action_detail_subject());
}

/// The sidebar under a fault whose backend's own text is the stale message,
/// while the `!!` line ages out. @p stale is the backend's own fault, if it has one.
void check_sidebar_holds_the_cause(LVGLUITestFixture& fx, StaleFaultBackend* stale) {
    auto& ams = AmsState::instance();
    auto& print = fx.state().print_state();

    SECTION("the cause outlives its `!!` line") {
        print.set_last_gcode_error(kLane3Fault, wall_now());
        ams.set_action(AmsAction::ERROR);
        pump(fx);
        REQUIRE(sidebar_detail() == kLane3Fault);

        print.set_last_gcode_error(kLane3Fault, wall_now() - 60.0);
        lv_subject_notify(print.get_print_state_enum_subject());
        pump(fx);
        CHECK(sidebar_detail() == kLane3Fault);
        CHECK(ams.fault_cause() == kLane3Fault);

        SECTION("the fault clearing drops it") {
            if (stale) {
                stale->set_fault(false);
            }
            ams.set_action(AmsAction::IDLE);
            pump(fx);
            CHECK(ams.fault_cause().empty());
            CHECK(sidebar_detail() == kStaleMessage);
            ams.set_action(AmsAction::ERROR);
            pump(fx);
            CHECK(sidebar_detail() == kStaleMessage);
            ams.set_action(AmsAction::IDLE);
        }
    }
    SECTION("a cause arriving after the ERROR edge") {
        print.set_last_gcode_error("", 0.0);
        ams.set_action(AmsAction::ERROR);
        pump(fx);
        REQUIRE(sidebar_detail() == kStaleMessage);
        REQUIRE(ams.fault_cause().empty());

        test::set_wire_state(fx.state(), PrintJobState::PAUSED);
        pump(fx);
        print.set_print_stop_reason(kLane3Fault);
        pump(fx);
        CHECK(sidebar_detail() == kLane3Fault);
    }
    SECTION("narration still wins") {
        print.set_last_gcode_error(kLane3Fault, wall_now());
        ams.set_action(AmsAction::ERROR);
        ams.set_narration_phase(0, "Brush nozzle");
        pump(fx);
        CHECK(sidebar_detail() == "Brush nozzle");
        ams.set_narration_phase(-1, "");
    }

    print.set_last_gcode_error("", 0.0);
    ams.set_action_detail("");
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "AmsState holds a fault's cause for the sidebar",
                 "[ams-standing-fault][ams]") {
    auto* backend = install(*this);
    backend->set_fault(true);
    test::set_wire_state(state(), PrintJobState::STANDBY);
    AmsState::instance().set_action_detail(kStaleMessage);
    pump(*this);

    check_sidebar_holds_the_cause(*this, backend);

    uninstall(*this);
}

namespace {

const std::string kLane1Fault =
    "lane1 filament failed to trigger pre extruder gear toolhead sensor, CHECK FILAMENT PATH";

bool ejects(const std::optional<ErrorEvent>& ev, const std::string& lane) {
    if (!ev) {
        return false;
    }
    for (const auto& a : ev->recovery_actions) {
        if (a.gcode == "LANE_UNLOAD LANE=" + lane) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A second fault while the first stands takes its own cause",
                 "[ams-standing-fault][afc]") {
    auto& ams = AmsState::instance();
    auto* raw = install_afc(*this, PrintJobState::STANDBY);

    state().print_state().set_last_gcode_error(kLane3Fault, wall_now());
    raw->feed_stale_error();
    ams.set_action(AmsAction::ERROR);
    pump(*this);
    REQUIRE(sidebar_detail() == kLane3Fault);
    REQUIRE(ejects(ams.standing_fault(), "lane3"));

    // error_state never drops; the next `!!` names lane1.
    state().print_state().set_last_gcode_error(kLane1Fault, wall_now());
    lv_subject_notify(state().print_state().get_print_state_enum_subject());
    pump(*this);
    CHECK(sidebar_detail() == kLane1Fault);
    const auto ev = ams.standing_fault();
    REQUIRE(ev.has_value());
    CHECK(ev->detail == kLane1Fault);
    CHECK(ejects(ev, "lane1"));
    CHECK_FALSE(ejects(ev, "lane3"));

    state().print_state().set_last_gcode_error("", 0.0);
    raw->feed_afc({{"error_state", false}, {"current_state", "Idle"}});
    uninstall(*this);
}
