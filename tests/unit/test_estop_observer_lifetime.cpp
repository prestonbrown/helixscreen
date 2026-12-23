// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// EmergencyStopOverlay is a process singleton and the PrinterState it observes is not: a soft
// restart rebuilds the subjects. Its observer guards need get_subjects_lifetime(), or their reset
// frees observer nodes lv_subject_deinit() already freed (THREADING.md section 5).

#include "ui_emergency_stop.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/emergency_stop_test_access.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <lvgl.h>

#include "../catch_amalgamated.hpp"

namespace {

using Access = EmergencyStopOverlayTestAccess;

/// Canary proving the rebuilt subject's observer list is still intact after the
/// estop guards reset. Its node is the only one legitimately on that list.
int g_sentinel_fires = 0;

void sentinel_cb(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    ++g_sentinel_fires;
}

/// Push a value the subject is not already holding — lv_subject_set_int()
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

TEST_CASE_METHOD(LVGLUITestFixture,
                 "EmergencyStopOverlay re-create rebinds to the rebuilt subjects",
                 "[recovery][threading][lifetime]") {
    auto& estop = EmergencyStopOverlay::instance();
    Access::reset_recovery_reason(estop);
    Access::reset_suppression(estop); // don't inherit a window from an earlier test

    estop.init(state(), api());
    estop.create();

    state().deinit_subjects();
    state().init_subjects(true);

    estop.init(state(), api());
    estop.create();

    // create() re-arms the first-fire skip, so burn it with a state the recovery path ignores.
    state().set_klippy_state_sync(KlippyState::READY);
    process_lvgl(50);
    REQUIRE(Access::recovery_reason(estop) == RecoveryReason::NONE);

    state().set_klippy_state_sync(KlippyState::SHUTDOWN);
    process_lvgl(50);
    CHECK(Access::recovery_reason(estop) == RecoveryReason::SHUTDOWN);
    CHECK(lv_obj_find_by_name(lv_screen_active(), "klipper_recovery_card") != nullptr);

    estop.deinit_subjects();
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
