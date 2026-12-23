// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A shutdown that lands inside a suppression window is latched, and a re-check surfaces it when
// the window ends (#1345). A klippy READY clears the latch: what it held no longer exists.

#include "ui_emergency_stop.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "printer_state.h"

#include <lvgl.h>
#include <optional>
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
        publish(helix::KlippyState::ERROR);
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
