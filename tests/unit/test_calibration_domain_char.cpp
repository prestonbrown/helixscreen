// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_calibration_domain_char.cpp
 * @brief Status JSON to the calibration subjects: retraction lengths in hundredths of a
 *        millimeter, the manual probe's Z in microns, motors on or off.
 */

#include "../test_helpers/fresh_printer_state.h"
#include "app_globals.h"
#include "printer_calibration_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE_METHOD(FreshPrinterState, "Calibration characterization: manual probe updates from JSON",
                 "[characterization][calibration][manual_probe]") {
    struct Row {
        json status;
        int active, microns;
    };
    // One sequence: an absent key leaves its subject where it was.
    const Row rows[] = {
        {{{"manual_probe", {{"is_active", true}, {"z_position", 0.125}}}}, 1, 125},
        {{{"manual_probe", {{"z_position", 0.025}}}}, 1, 25},
        {{{"manual_probe", {{"z_position", 1.234}}}}, 1, 1234},
        {{{"manual_probe", {{"z_position", -0.05}}}}, 1, -50},
        {{{"toolhead", {{"position", {100.0, 200.0, 30.0}}}}}, 1, -50},
        {{{"manual_probe", {{"is_active", false}}}}, 0, -50},
    };
    auto& cal = state.calibration_state();
    for (const Row& row : rows) {
        CAPTURE(row.status.dump());
        state.update_from_status(row.status);
        CHECK(lv_subject_get_int(cal.get_manual_probe_active_subject()) == row.active);
        CHECK(lv_subject_get_int(cal.get_manual_probe_z_position_subject()) == row.microns);
    }
}

TEST_CASE_METHOD(FreshPrinterState, "Calibration characterization: motor state updates from JSON",
                 "[characterization][calibration][motors]") {
    auto steppers = [](bool x, bool others) -> json {
        return {{"stepper_enable",
                 {{"steppers",
                   {{"stepper_x", x},
                    {"stepper_y", others},
                    {"stepper_z", others},
                    {"extruder", others}}}}}};
    };
    struct Row {
        json status;
        int enabled;
    };
    const Row rows[] = {
        {steppers(true, true), 1},
        // idle_timeout is activity, not motor state.
        {{{"idle_timeout", {{"state", "Idle"}}}}, 1},
        {steppers(false, false), 0},
        {{{"toolhead", {{"position", {100.0, 200.0, 30.0}}}}}, 0},
        {steppers(true, false), 1}, // any one stepper counts
    };
    for (const Row& row : rows) {
        CAPTURE(row.status.dump());
        state.update_from_status(row.status);
        CHECK(lv_subject_get_int(state.calibration_state().get_motors_enabled_subject()) ==
              row.enabled);
    }
}
