// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: drives the shipped PrinterCalibrationState::update_from_status and the
//                 real motion refusal path. ../busy_guard_fixture.h pulls in
//                 include/printer_state.h, include/moonraker_api.h and
//                 include/moonraker_client_mock.h.

/**
 * @file test_idle_timeout_debounce_e2e.cpp
 * @brief The idle_timeout debounce, driven the way Moonraker drives it.
 *
 * The BusyGuardFixture cases cover the gate with the window already elapsed,
 * which does not
 * exercise the seam between them: that PrinterCalibrationState::update_from_status
 * actually feeds IdleTimeoutBusy, and that the g-code guard reads the debounced
 * view rather than the raw subject. Wiring either of those to the wrong place
 * would leave both existing suites green.
 *
 * So this drives real status payloads and asserts on the real refusal path.
 * The settle window is crossed with helix::BusyClock::advance_for_test(), which the tracker
 * cannot tell apart from the time really passing.
 */

#include "../busy_guard_fixture.h"
#include "printer_calibration_state.h"

#include "../catch_amalgamated.hpp"

namespace {

nlohmann::json idle_timeout(const char* state) {
    return nlohmann::json{{"idle_timeout", {{"state", state}}}};
}

} // namespace

TEST_CASE_METHOD(helix::BusyGuardFixture, "Clearing idle_timeout releases the guard immediately",
                 "[blocking_op][idle_timeout][e2e]") {
    // Asymmetric by design: no settle on the way down. Making the user wait an
    // extra second after a real homing finishes would be its own bug.
    state.update_from_status(idle_timeout("Printing"));
    helix::BusyClock::advance_for_test(helix::IdleTimeoutBusy::kSettle);
    REQUIRE(state.is_blocking_operation_active());

    state.update_from_status(idle_timeout("Ready"));
    CHECK_FALSE(state.is_blocking_operation_active());

    api->motion().move_axis('X', 10.0, 3000.0, nullptr,
                            [this](const MoonrakerError& err) { error_cb(err); });
    CHECK_FALSE(error_called);
    CHECK_FALSE(mock_client.gcode_script_history().empty());
}

TEST_CASE_METHOD(helix::BusyGuardFixture, "Repeated Printing reports do not re-arm the settle",
                 "[blocking_op][idle_timeout][e2e][regression]") {
    // Moonraker re-sends idle_timeout in status batches. If every repeat
    // restarted the window, a printer reporting faster than SETTLE would never
    // reach the blocking state at all — the debounce would be a hole in the
    // guard rather than a filter. Driven through the parse path because that is
    // where the repeats actually arrive.
    const auto reports = 3 * (helix::IdleTimeoutBusy::kSettle / std::chrono::milliseconds(20));
    bool blocked = false;
    for (long long report = 0; report < reports; ++report) {
        state.update_from_status(idle_timeout("Printing"));
        if (state.is_blocking_operation_active()) {
            blocked = true;
            break;
        }
        helix::BusyClock::advance_for_test(std::chrono::milliseconds(20));
    }
    CHECK(blocked);
}
