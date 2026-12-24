// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 356C LLC

#include "ui_emergency_stop.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "ams_backend_mock.h"
#include "ams_error_bridge.h"
#include "ams_lane_move.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "error_event.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"
#include "recovery_fault_overlay.h"
#include "recovery_hub_block.h"
#include "recovery_modal_presenter.h"

#include <functional>
#include <lvgl.h>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using Access = EmergencyStopOverlayTestAccess;

// The fault dialog's card for a load the hub refused (#2186): Load and Resume
//        waits on the hub reading clear, and the jog moves the lane in the hub.

namespace {

/// A filament system that can jog a lane, with a hub reading the test sets.
class HubMoverBackend : public helix::AmsBackendMock, public helix::ILaneMove {
  public:
    HubMoverBackend() : AmsBackendMock(4) {}

    [[nodiscard]] void* capability(helix::TypeTag tag) override {
        if (tag == helix::type_tag<helix::ILaneMove>()) {
            return static_cast<helix::ILaneMove*>(this);
        }
        return AmsBackendMock::capability(tag);
    }

    helix::AmsError move_lane(int slot_index, float distance_mm,
                              std::function<void(bool)> on_done) override {
        moves.emplace_back(slot_index, distance_mm);
        pending_done = std::move(on_done);
        return helix::AmsErrorHelper::success();
    }

    [[nodiscard]] float jog_travel_limit_mm(int) const override {
        return limit;
    }

    [[nodiscard]] bool load_completed(int slot_index) const override {
        return loaded_lane == slot_index;
    }

    [[nodiscard]] std::optional<bool> hub_holds_filament(int slot_index) const override {
        read_lane = slot_index;
        return hub;
    }

    /// The firmware answers the last move.
    void finish_move() {
        REQUIRE(pending_done);
        auto done = std::move(pending_done);
        pending_done = nullptr;
        done(true);
        helix::ui::UpdateQueue::instance().drain();
    }

    std::optional<bool> hub = true;
    float limit = 80.0f;
    int loaded_lane = -1;
    mutable int read_lane = -1;
    std::vector<std::pair<int, float>> moves;
    std::function<void(bool)> pending_done;
};

helix::RecoveryAction load_action() {
    helix::RecoveryAction load{"Load T2", "T2", "afc::load_lane", "primary"};
    load.requires_paused = true;
    load.waits_for_clear_hub = true;
    load.resume_after_load_lane = 2;
    return load;
}

helix::ErrorEvent hub_blocked_event() {
    helix::ErrorEvent e;
    e.source = helix::ErrorSource::AFC;
    e.severity = helix::ErrorSeverity::CRITICAL;
    e.title = "Filament System Error";
    e.detail = "lane3 couldn't load: lane2's filament is still in the hub.";
    e.recovery_actions = {
        load_action(),
        {"Eject lane2", "LANE_UNLOAD LANE=lane2", "afc::lane_unload", ""},
        {"Recover", "AFC_RESET", "afc::reset", "danger"},
    };
    e.hub_blocked = helix::HubBlockedLoad{2, 1, "lane2", "The hub is clear. lane3 can load now."};
    return e;
}

lv_obj_t* named(const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(lv_screen_active(), name);
    REQUIRE(obj != nullptr);
    return obj;
}

bool disabled(const char* name) {
    return lv_obj_has_state(named(name), LV_STATE_DISABLED);
}

bool shown(const char* name) {
    return !lv_obj_is_hidden(named(name));
}

void set_paused(bool paused) {
    get_printer_state().update_from_status({{"pause_resume", {{"is_paused", paused}}}});
    helix::ui::UpdateQueue::instance().drain();
}

void refresh_ams() {
    helix::AmsState::instance().bump_data_revision();
    helix::ui::UpdateQueue::instance().drain();
}

/// The backend under test as the app's filament system, and a paused print.
struct HubScope {
    HubScope() : backend(new HubMoverBackend) {
        helix::AmsState::instance().set_backend(std::unique_ptr<HubMoverBackend>(backend));
        set_paused(true);
    }
    ~HubScope() {
        set_paused(false);
        helix::AmsState::instance().set_backend(nullptr);
    }
    HubMoverBackend* backend;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Hub block: the dialog holds the load until the hub clears",
                 "[hub_blocked][modal]") {
    HubScope scope;
    helix::ui::RecoveryModalPresenter presenter(api());
    helix::ErrorEvent event = hub_blocked_event();
    auto present = [&] {
        presenter.present(event);
        process_lvgl(20);
        REQUIRE(presenter.is_visible());
    };

    SECTION("in a paused print") {
        present();
        // The hub is read for the lane that could not load.
        CHECK(scope.backend->read_lane == 2);
        CHECK(shown("hub_lane_card"));
        CHECK(shown("hub_jog_row"));
        CHECK(shown("hub_state_filament"));
        CHECK_FALSE(shown("hub_state_clear"));
        CHECK(disabled("btn_primary"));

        scope.backend->hub = false;
        refresh_ams();
        process_lvgl(20);
        CHECK_FALSE(disabled("btn_primary"));
        CHECK(shown("hub_state_clear"));
        CHECK(shown("dialog_message_hub_clear"));
        CHECK_FALSE(shown("dialog_message"));

        // A hub that stops reading at all holds the load again.
        scope.backend->hub = std::nullopt;
        refresh_ams();
        process_lvgl(20);
        CHECK(disabled("btn_primary"));
    }
    SECTION("the hold is on the load, not on the primary slot") {
        // The set without the load (it left when the print stopped being paused):
        // Eject moves into the primary slot and must stay live.
        event.recovery_actions.erase(event.recovery_actions.begin());
        present();
        CHECK(shown("hub_lane_card"));
        CHECK_FALSE(disabled("btn_primary"));
    }
    SECTION("outside a paused print the fault has no jog") {
        set_paused(false);
        present();
        CHECK(lv_obj_find_by_name(helix::ui::get_recovery_fault_overlay().surface(),
                                  "hub_lane_card") == nullptr);
    }
    SECTION("a later fault without a blocked hub has no jog") {
        present();
        presenter.dismiss();
        process_lvgl(20);
        event.hub_blocked.reset();
        present();
        CHECK(lv_obj_find_by_name(helix::ui::get_recovery_fault_overlay().surface(),
                                  "hub_lane_card") == nullptr);
    }

    presenter.dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Hub block: the jog moves the lane in the hub, one bounded step "
                 "at a time",
                 "[hub_blocked][modal]") {
    HubScope scope;
    scope.backend->limit = 25.0f;
    helix::ui::RecoveryModalPresenter presenter(api());
    presenter.present(hub_blocked_event());
    process_lvgl(20);
    REQUIRE(presenter.is_visible());

    // The hub holds filament: Feed would push into it.
    CHECK(disabled("btn_jog_feed"));
    CHECK_FALSE(disabled("btn_jog_retract"));

    lv_obj_send_event(named("btn_jog_retract"), LV_EVENT_CLICKED, nullptr);
    REQUIRE(scope.backend->moves.size() == 1);
    CHECK(scope.backend->moves[0] == std::make_pair(1, -10.0f));
    // One move at a time: a second tap while it runs sends nothing.
    CHECK(disabled("btn_jog_retract"));
    lv_obj_send_event(named("btn_jog_retract"), LV_EVENT_CLICKED, nullptr);
    CHECK(scope.backend->moves.size() == 1);

    scope.backend->finish_move();
    CHECK_FALSE(disabled("btn_jog_retract"));
    lv_obj_send_event(named("btn_jog_retract"), LV_EVENT_CLICKED, nullptr);
    scope.backend->finish_move();
    REQUIRE(scope.backend->moves.size() == 2);
    // Net 20 mm back; another 10 would pass the 25 mm limit.
    CHECK(disabled("btn_jog_retract"));
    lv_obj_send_event(named("btn_jog_retract"), LV_EVENT_CLICKED, nullptr);
    CHECK(scope.backend->moves.size() == 2);
    // A 5 mm step still fits.
    lv_obj_send_event(named("zo_step_0"), LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(disabled("btn_jog_retract"));

    // Once the hub reads clear, Retract has nothing left to pull and Feed opens.
    scope.backend->hub = false;
    refresh_ams();
    process_lvgl(20);
    CHECK(disabled("btn_jog_retract"));
    CHECK_FALSE(disabled("btn_jog_feed"));
    lv_obj_send_event(named("btn_jog_feed"), LV_EVENT_CLICKED, nullptr);
    REQUIRE(scope.backend->moves.size() == 3);
    CHECK(scope.backend->moves[2] == std::make_pair(1, 5.0f));
    // The jog leaves the dialog up.
    CHECK(presenter.is_visible());

    scope.backend->finish_move();
    presenter.dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Hub block: the tapped load starting keeps its fault answered",
                 "[hub_blocked][modal][ams-bridge]") {
    // The load the tap sent leaving Idle is that answer at work, not a new
    // operation: the same fault re-sent meanwhile must not put live buttons
    // back over it, and Resume still follows the load.
    HubScope scope;
    scope.backend->hub = false;
    helix::ui::RecoveryModalPresenter presenter(api());
    helix::AmsErrorBridge bridge(presenter);
    bridge.start();
    presenter.present(hub_blocked_event());
    process_lvgl(20);
    REQUIRE(presenter.is_visible());

    lv_obj_send_event(named("btn_primary"), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    REQUIRE(presenter.watching_load());

    helix::AmsState::instance().set_action(helix::AmsAction::LOADING);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    presenter.present(hub_blocked_event());
    process_lvgl(20);
    CHECK_FALSE(presenter.is_visible());
    CHECK(presenter.watching_load());

    helix::AmsState::instance().set_action(helix::AmsAction::IDLE);
    helix::ui::UpdateQueue::instance().drain();
    presenter.dismiss();
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Hub block: Resume is offered once the load finishes, the fault again if it fails",
                 "[hub_blocked][modal]") {
    HubScope scope;
    scope.backend->hub = false;
    helix::ui::RecoveryModalPresenter presenter(api());
    presenter.present(hub_blocked_event());
    process_lvgl(20);
    REQUIRE(presenter.is_visible());
    REQUIRE_FALSE(disabled("btn_primary"));

    lv_obj_send_event(named("btn_primary"), LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    CHECK_FALSE(presenter.is_visible());

    SECTION("the load finishes: Resume is offered") {
        // Still loading, and the same fault without a new episode keeps the watch.
        refresh_ams();
        presenter.present(hub_blocked_event());
        process_lvgl(20);
        CHECK_FALSE(presenter.is_visible());
        lv_obj_t* before = Modal::get_top();
        scope.backend->loaded_lane = 2;
        refresh_ams();
        process_lvgl(20);
        lv_obj_t* resume = Modal::get_top();
        REQUIRE(resume != nullptr);
        CHECK(resume != before);
        CHECK_FALSE(presenter.is_visible());
        Modal::hide(resume);
    }

    SECTION("an ERROR edge after the load went out withdraws the offer") {
        presenter.begin_fault_episode();
        lv_obj_t* before = Modal::get_top();
        scope.backend->loaded_lane = 2;
        refresh_ams();
        process_lvgl(20);
        CHECK(Modal::get_top() == before);
    }

    SECTION("the load fails: the same fault shows again") {
        // The filament system faults again after the load went out.
        presenter.begin_fault_episode();
        presenter.present(hub_blocked_event());
        process_lvgl(20);
        CHECK(presenter.is_visible());
        // The failure ends the watch: the lane reading loaded later offers nothing.
        lv_obj_t* fault = Modal::get_top();
        scope.backend->loaded_lane = 2;
        refresh_ams();
        process_lvgl(20);
        CHECK(Modal::get_top() == fault);
        presenter.dismiss();
    }
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Hub block: Resume sends only while the lane is loaded and no fault is up",
                 "[hub_blocked][modal]") {
    HubScope scope;
    helix::ui::RecoveryModalPresenter presenter(api());
    scope.backend->loaded_lane = 2;
    CHECK(RecoveryModalPresenterTestAccess::resume_still_due(presenter, 2));

    // The lane left the toolhead before the answer.
    CHECK_FALSE(RecoveryModalPresenterTestAccess::resume_still_due(presenter, 1));

    // A fault dialog is up.
    presenter.present(hub_blocked_event());
    process_lvgl(20);
    REQUIRE(presenter.is_visible());
    CHECK_FALSE(RecoveryModalPresenterTestAccess::resume_still_due(presenter, 2));
    presenter.dismiss();
    process_lvgl(20);

    // Resumed or cancelled elsewhere.
    set_paused(false);
    CHECK_FALSE(RecoveryModalPresenterTestAccess::resume_still_due(presenter, 2));
}

// show_recovery_for() must not touch UI state on the caller's thread.
//
// Its callers are background threads: MoonrakerClient's event handler runs on
// the libhv event loop (KLIPPY_DISCONNECTED / KLIPPY_SHUTDOWN), and
// AbortManager reaches it the same way — abort_manager.cpp even documents
// relying on it to defer for them.
//
// Dialog *creation* was always deferred. What was not: the preamble read and
// wrote recovery_dialog_ and recovery_reason_ and queried ModalStack directly
// on the calling thread, racing the main thread doing the same during teardown.
//
// Asserting "a dialog appeared" cannot catch that — it appears either way,
// because the inner hop was always there. recovery_reason_ is the discriminator:
// it must still be untouched when the background call returns, and settle only
// once the queue drains.
//
// This test is only meaningful because ui_emergency_stop.o is linked into the
// test binary. A hand-written copy in ui_test_utils.cpp would make anything
// asserted here validate the copy instead of the shipped code.

TEST_CASE_METHOD(LVGLUITestFixture, "show_recovery_for defers all UI state off the caller's thread",
                 "[recovery][threading]") {
    auto& estop = EmergencyStopOverlay::instance();
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop); // don't inherit a window from an earlier test
    REQUIRE(Access::recovery_reason(estop) == RecoveryReason::NONE);

    // Exactly how MoonrakerClient's event handler reaches this.
    std::thread bg([&estop]() { estop.show_recovery_for(RecoveryReason::SHUTDOWN); });
    bg.join();

    // The call has fully returned on the background thread. Nothing it owns may
    // have moved yet — reading SHUTDOWN here means the preamble mutated shared
    // state off the main thread.
    CHECK(Access::recovery_reason(estop) == RecoveryReason::NONE);

    process_lvgl(50);

    // ...and the work must still actually happen, not merely be dropped.
    CHECK(Access::recovery_reason(estop) == RecoveryReason::SHUTDOWN);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") != nullptr);
}
