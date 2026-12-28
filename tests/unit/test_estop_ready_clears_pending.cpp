// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A shutdown that lands inside a suppression window is LATCHED rather than
// dropped, and a re-check surfaces it when the window ends (#1345). That latch
// needs an exit for the case it was built to tolerate: klippy coming back.
//
// The klippy_state READY observer clears pending_recovery_reason_ for exactly
// that reason - anything the window was holding describes a state that no
// longer exists, and leaving it set makes the re-check raise a full-screen
// recovery dialog for a shutdown the printer already recovered from, seconds
// after it came back.
//
// Covered nowhere else: the existing latch tests drive show_recovery_for()
// and deinit_subjects(), never a klippy READY through the observer, and the
// observer tests that do deliver READY assert on recovery_reason_ rather than
// on the latch.
//
// A user-initiated restart's window holds a fault the same way: a Restart
// Klipper into a persistent ERROR, whose STARTUP Klippy never reported, shows
// the recovery dialog when the window closes.

#include "ui_emergency_stop.h"
#include "ui_update_queue.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "moonraker_api.h"
#include "printer_state.h"

#include <lvgl.h>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {
using Access = EmergencyStopOverlayTestAccess;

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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A restart that comes back into ERROR with no STARTUP shows the dialog at once",
                 "[recovery][restart_in_flight]") {
    auto& estop = EmergencyStopOverlay::instance();
    estop.init(state(), api());
    restart_from_ready(estop, state());

    // Klippy is back in its persistent fault; the STARTUP between was never
    // published. Klipper reports ERROR only from a failed startup, so the
    // restart is over and the dialog shows without waiting out the window.
    state().apply_klippy_status(json{{"state", "error"}, {"state_message", "Config error"}});
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(Access::recovery_reason(estop) == RecoveryReason::ERROR);
    CHECK(recovery_cards() == 1);

    // Nothing is left behind to raise a second one.
    lv_tick_inc(recovery_suppression::kRestartFlagTimeout);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(recovery_cards() == 1);

    tear_down(estop);
}

TEST_CASE_METHOD(LVGLUITestFixture, "A restart that comes back READY shows no dialog",
                 "[recovery][restart_in_flight]") {
    auto& estop = EmergencyStopOverlay::instance();
    estop.init(state(), api());
    restart_from_ready(estop, state());

    // The shutdown a restart passes on its way down, then Klipper is back.
    state().set_klippy_state_sync(helix::KlippyState::SHUTDOWN);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();
    state().set_klippy_state_sync(helix::KlippyState::READY);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();

    lv_tick_inc(recovery_suppression::kRestartFlagTimeout);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(Access::recovery_reason(estop) == RecoveryReason::NONE);
    CHECK(recovery_cards() == 0);

    tear_down(estop);
}

TEST_CASE_METHOD(LVGLUITestFixture, "A klippy READY drops the shutdown the window was holding",
                 "[recovery][suppress][1345]") {
    auto& estop = EmergencyStopOverlay::instance();
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop);
    Access::reset_pending_recovery_reason(estop);
    // The restart guard is sampled by the READY handler and declines the
    // re-check on its own; leaving it armed would make the final assertion
    // pass whether or not the latch was cleared.
    Access::set_restart_in_progress(estop, false);

    // Wired exactly as PrinterSession::init_panel_subjects() does it.
    estop.init(state(), api());
    estop.create();

    // create() re-arms the deliberate first-fire skip, so burn it with a
    // transition the recovery path ignores. Without this the READY below is
    // the skipped fire and the test would pass against a missing clear.
    state().set_klippy_state_sync(helix::KlippyState::STARTUP);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();

    // The host goes down inside an intentional-restart window: swallowed for
    // now, latched, with a one-shot re-check armed for the far end.
    estop.suppress_recovery_dialog(1000);
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(Access::pending_recovery_reason(estop) == RecoveryReason::SHUTDOWN);
    REQUIRE(Access::recovery_reason(estop) == RecoveryReason::NONE);
    // The re-check really is armed, so "nothing appears" below is a decision
    // the code made rather than a timer that was never scheduled.
    REQUIRE(Access::recheck_timer_armed(estop));

    // Klipper comes back well inside the window.
    state().set_klippy_state_sync(helix::KlippyState::READY);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(Access::pending_recovery_reason(estop) == RecoveryReason::NONE);

    // Past the window. The re-check fires with nothing behind it, so the user
    // is not shown a recovery dialog for a printer that is already running.
    process_lvgl(1500);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(Access::recovery_reason(estop) == RecoveryReason::NONE);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") == nullptr);

    estop.deinit_subjects();
    Access::reset_suppression(estop);
    Access::reset_pending_recovery_reason(estop);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture, "Without a klippy READY the latched shutdown still surfaces",
                 "[recovery][suppress][1345]") {
    // The control for the test above. If the latch were cleared by something
    // other than the READY - the window expiring, the re-check running, a stray
    // reset - the first test would pass with the observer's clear deleted, and
    // this one would fail.
    auto& estop = EmergencyStopOverlay::instance();
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop);
    Access::reset_pending_recovery_reason(estop);
    Access::set_restart_in_progress(estop, false);

    estop.init(state(), api());
    estop.create();

    state().set_klippy_state_sync(helix::KlippyState::STARTUP);
    process_lvgl(20);
    helix::ui::UpdateQueue::instance().drain();

    estop.suppress_recovery_dialog(1000);
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(Access::pending_recovery_reason(estop) == RecoveryReason::SHUTDOWN);

    // No READY is ever delivered - the printer stayed down.
    process_lvgl(1500);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(Access::recovery_reason(estop) == RecoveryReason::SHUTDOWN);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") != nullptr);

    estop.deinit_subjects();
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop);
    Access::reset_pending_recovery_reason(estop);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A held shutdown shows as the fault Klippy is in when it surfaces",
                 "[recovery][suppress]") {
    auto& estop = EmergencyStopOverlay::instance();
    estop.init(state(), api());
    restart_from_ready(estop, state());
    Access::set_restart_in_progress(estop, false);

    // Inside a window, Klippy lands in ERROR and a shutdown event arrives after it.
    estop.suppress_recovery_dialog(1000);
    state().apply_klippy_status(json{{"state", "error"}, {"state_message", "Config error"}});
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(Access::pending_recovery_reason(estop) == RecoveryReason::SHUTDOWN);

    process_lvgl(1500);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(Access::recovery_reason(estop) == RecoveryReason::ERROR);
    CHECK(recovery_cards() == 1);

    tear_down(estop);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A held shutdown with Klippy READY when it surfaces shows nothing",
                 "[recovery][suppress]") {
    auto& estop = EmergencyStopOverlay::instance();
    estop.init(state(), api());
    restart_from_ready(estop, state());
    Access::set_restart_in_progress(estop, false);

    // A shutdown held while Klippy reads READY, with no READY edge after it to
    // clear the latch.
    estop.suppress_recovery_dialog(1000);
    estop.show_recovery_for(RecoveryReason::SHUTDOWN);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(Access::pending_recovery_reason(estop) == RecoveryReason::SHUTDOWN);

    process_lvgl(1500);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(Access::recovery_reason(estop) == RecoveryReason::NONE);
    CHECK(Access::pending_recovery_reason(estop) == RecoveryReason::NONE);
    CHECK(recovery_cards() == 0);

    tear_down(estop);
}
