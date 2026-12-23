// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_calibration_domain_char.cpp
 * @brief Status JSON to the calibration subjects: retraction lengths in hundredths of a
 *        millimeter, the manual probe's Z in microns, motors on or off.
 */

#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "printer_calibration_state.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

// Helper to get subject by XML name (requires init_subjects(true))
static lv_subject_t* get_subject_by_name(const char* name) {
    return lv_xml_get_subject(NULL, name);
}

TEST_CASE("Calibration characterization: firmware retraction updates from JSON",
          "[characterization][calibration][retraction]") {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(true);

    state.update_from_status({{"firmware_retraction",
                               {{"retract_length", 0.8},
                                {"retract_speed", 35},
                                {"unretract_extra_length", 0.05},
                                {"unretract_speed", 25}}}});
    state.update_from_status({{"toolhead", {{"position", {100.0, 200.0, 30.0}}}}});

    CHECK(lv_subject_get_int(get_subject_by_name("retract_length")) == 80);
    CHECK(lv_subject_get_int(get_subject_by_name("retract_speed")) == 35);
    CHECK(lv_subject_get_int(get_subject_by_name("unretract_extra_length")) == 5);
    CHECK(lv_subject_get_int(get_subject_by_name("unretract_speed")) == 25);
}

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

// M84 clears homed_axes on every Klipper printer; not all firmware reports
// stepper_enable.steppers (the AD5M's is empty).
TEST_CASE_METHOD(FreshPrinterState, "Calibration characterization: homed_axes motor state tracking",
                 "[characterization][calibration][homed_axes]") {
    struct Row {
        json status;
        int enabled;
    };
    const Row rows[] = {
        {{{"toolhead", {{"homed_axes", "xyz"}}}}, 1},
        {{{"toolhead", {{"homed_axes", ""}}}}, 0},
        {{{"toolhead", {{"position", {100.0, 200.0, 30.0, 0.0}}}}}, 0},
        {{{"toolhead", {{"homed_axes", "xy"}}}}, 1},
        {{{"toolhead", {{"homed_axes", ""}}}, {"stepper_enable", json::object()}}, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.status.dump());
        state.update_from_status(row.status);
        CHECK(lv_subject_get_int(state.calibration_state().get_motors_enabled_subject()) ==
              row.enabled);
    }
}
