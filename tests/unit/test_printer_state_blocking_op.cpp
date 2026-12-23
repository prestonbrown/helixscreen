// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_state_blocking_op.cpp
 * @brief Tests for the "blocking non-print operation in progress" signal.
 *
 * PrinterState::is_blocking_operation_active() is the predicate that a later
 * send-boundary guard uses to refuse discretionary g-code (fan/temp/LED/moves)
 * while the printer is executing a blocking non-print op (G28, BED_MESH_CALIBRATE,
 * QGL, PROBE_ACCURACY, manual probe, long macro).
 *
 * Signal =
 *     (idle_timeout.state == "Printing" AND print_job_state NOT IN {PRINTING, PAUSED})
 *     OR manual_probe.is_active
 *
 * The idle_timeout.state == "Printing" flag is Klipper's canonical busy indicator,
 * true for the whole duration of ANY blocking command issued from idle. Excluding
 * real file prints (PRINTING/PAUSED) keeps mid-print fan/temp tweaks working.
 *
 * These tests drive the underlying subjects directly (no mock idle_timeout
 * plumbing) and also exercise the JSON parse path in
 * PrinterCalibrationState::update_from_status via PrinterState::update_from_status.
 */

#include "../../include/printer_calibration_state.h"
#include "../../include/printer_state.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "printer_print_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

class BlockingOpFixture : public LVGLTestFixture {
  public:
    BlockingOpFixture() {
        state.init_subjects(false);
        state.set_klippy_state_sync(KlippyState::READY);
    }

    // Every case here means "a blocking op is under way", i.e. one that has
    // already outlasted the IdleTimeoutBusy settle window. Back-date the
    // debounce so these read as sustained rather than just-started; the settle
    // behaviour itself is covered in test_idle_timeout_debounce_e2e.cpp.
    void set_idle_timeout_printing(int v) {
        helix::PrinterStateTestAccess::set_sustained_idle_timeout_printing(state, v != 0);
    }

    void set_manual_probe(int v) {
        lv_subject_set_int(state.calibration_state().get_manual_probe_active_subject(), v);
    }

    void set_print_state(PrintJobState s) {
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(), static_cast<int>(s));
    }

    PrinterState state;
};

} // namespace

// Case 3: once-per-episode busy-queue toast latch (#1108)
//
// When benign discretionary gcode queues behind a blocking op, the guard should
// tell the user ONCE per episode, not once per command. claim_busy_queue_toast()
// returns true for the first claim after the op starts, false thereafter, and
// re-arms on the op's falling edge (idle_timeout Ready, or manual_probe inactive).

TEST_CASE_METHOD(BlockingOpFixture, "claim_busy_queue_toast fires once per blocking episode",
                 "[printer_state][busy_guard]") {
    // The re-arm consults is_blocking_operation_active(), which excludes real file
    // prints — keep the fixture in a non-print state so the blocking signals apply.
    set_print_state(PrintJobState::STANDBY);

    auto idle_timeout = [&](const char* s) {
        state.update_from_status(nlohmann::json{{"idle_timeout", {{"state", s}}}});
    };
    auto manual_probe = [&](bool active) {
        state.update_from_status(nlohmann::json{{"manual_probe", {{"is_active", active}}}});
    };

    SECTION("idle_timeout episode: claimed once, then re-armed after it ends") {
        idle_timeout("Printing"); // episode 1 begins
        CHECK(state.calibration_state().claim_busy_queue_toast());
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

        idle_timeout("Ready");    // op flushes -> re-arm
        idle_timeout("Printing"); // episode 2 begins
        CHECK(state.calibration_state().claim_busy_queue_toast());
    }

    SECTION("manual-probe episode re-arms once it clears") {
        manual_probe(true); // probe episode begins (idle_timeout stays Ready/0)
        CHECK(state.calibration_state().claim_busy_queue_toast());
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

        manual_probe(false); // probe done -> composite clears -> re-arm
        manual_probe(true);  // new probe episode
        CHECK(state.calibration_state().claim_busy_queue_toast());
    }

    SECTION("idle_timeout bounce mid manual-probe does NOT re-toast (composite episode)") {
        // A PROBE_CALIBRATE / TESTZ session: manual_probe holds the block, but
        // idle_timeout bounces Printing->Ready between TESTZ moves. That bounce must
        // NOT re-arm the toast — it is still one episode (#1108 review, Finding 1).
        manual_probe(true);
        idle_timeout("Printing");
        CHECK(state.calibration_state().claim_busy_queue_toast()); // first tap -> toast
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast());

        idle_timeout("Ready"); // idle bounce, probe still active
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast()); // STILL suppressed
        idle_timeout("Printing");                                        // next TESTZ move
        CHECK_FALSE(state.calibration_state().claim_busy_queue_toast()); // STILL the same episode

        // Episode ends only when BOTH signals clear.
        manual_probe(false);
        idle_timeout("Ready");
        idle_timeout("Printing"); // a fresh homing/leveling episode
        CHECK(state.calibration_state().claim_busy_queue_toast());
    }
}

// Klippy-volatile state (#1129)
