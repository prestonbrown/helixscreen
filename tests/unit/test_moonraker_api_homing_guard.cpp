// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_api_homing_guard.cpp
 * @brief Tests for the "no app-initiated homing during an active print" guard.
 *
 * Layer 1 of the homing guard blocks a literal G28 at the gcode-send boundary in
 * BOTH MoonrakerAPI::execute_gcode (AMS auto-home, general controls) and
 * MoonrakerMotionAPI::execute_gcode (Home buttons, calibration auto-homes).
 *
 * Rationale: on loadcell-Z printers (AD5X) a G28 probes DOWN into the bed; issued
 * while a print is PRINTING or PAUSED it drives the nozzle into the part.
 */

#include "../../include/gcode_homing.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../lvgl_test_fixture.h"
#include "printer_print_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("is_homing_gcode matches G28 as first token, case-insensitive", "[homing_guard][gcode]") {
    // Positive: G28 is the first whitespace-delimited token on some line.
    CHECK(is_homing_gcode("G28"));
    CHECK(is_homing_gcode("g28"));
    CHECK(is_homing_gcode("G28 X"));
    CHECK(is_homing_gcode("G28 X Y"));
    CHECK(is_homing_gcode("G28 Z\nG1 X10"));
    CHECK(is_homing_gcode("  G28"));       // leading whitespace trimmed
    CHECK(is_homing_gcode("G1 X10\nG28")); // homing on a later line
    CHECK(is_homing_gcode("G28 ; comment"));

    // Negative: G28 only as an argument, a different command, or empty.
    CHECK_FALSE(is_homing_gcode("G1 X28"));
    CHECK_FALSE(is_homing_gcode("M28"));
    CHECK_FALSE(is_homing_gcode("G280"));
    CHECK_FALSE(is_homing_gcode("BED_MESH_CALIBRATE"));
    CHECK_FALSE(is_homing_gcode(""));
    CHECK_FALSE(is_homing_gcode("   \n  ")); // whitespace only
}

namespace {

class HomingGuardApiFixture : public LVGLTestFixture {
  public:
    HomingGuardApiFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        // execute_gcode()'s klippy-halted gate would otherwise reject everything:
        // subjects initialize to SHUTDOWN until a real state update arrives.
        state.set_klippy_state_sync(KlippyState::READY);
        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
    }

    ~HomingGuardApiFixture() override {
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    void set_print_state(PrintJobState s) {
        lv_subject_set_int(state.print_state().get_print_state_enum_subject(), static_cast<int>(s));
    }

    void error_cb(const MoonrakerError& err) {
        error_called = true;
        captured_error = err;
    }

    MoonrakerClientMock mock_client;
    PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

    bool error_called = false;
    MoonrakerError captured_error;
};

} // namespace

// Both senders refuse G28 while a print is active

TEST_CASE_METHOD(HomingGuardApiFixture, "homing is refused only while a print is active",
                 "[homing_guard][mock][motion]") {
    struct Row {
        const char* name;
        bool home_button; ///< motion().home_axes(), else execute_gcode()
        const char* input;
        PrintJobState print_state;
        bool refused;
    };
    const Row rows[] = {
        {"G28 printing", false, "G28", PrintJobState::PRINTING, true},
        {"G28 paused: head parked over the print", false, "G28 X Y", PrintJobState::PAUSED, true},
        {"G28 standby", false, "G28", PrintJobState::STANDBY, false},
        {"G28 complete", false, "G28", PrintJobState::COMPLETE, false},
        {"a move while printing", false, "G1 X10 F3000", PrintJobState::PRINTING, false},
        {"Home button printing", true, "", PrintJobState::PRINTING, true},
        {"Home button standby", true, "XY", PrintJobState::STANDBY, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name);
        error_called = false;
        mock_client.clear_gcode_script_history();
        set_print_state(row.print_state);
        const auto on_error = [this](const MoonrakerError& err) { error_cb(err); };
        if (row.home_button) {
            api->motion().home_axes(row.input, nullptr, on_error);
        } else {
            api->execute_gcode(row.input, nullptr, on_error);
        }

        CHECK(error_called == row.refused);
        CHECK(mock_client.gcode_script_history().empty() == row.refused);
        if (row.refused) {
            CHECK(captured_error.type == MoonrakerErrorType::NOT_READY);
            CHECK(captured_error.message == "Homing is disabled while a print is in progress");
        }
    }
}
