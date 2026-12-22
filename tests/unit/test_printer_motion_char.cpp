// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_motion_char.cpp
 * @brief PrinterState's motion subjects: positions in centimillimeters, factors
 *        in percent, Z offsets in microns.
 */

#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "printer_motion_state.h"
#include "printer_state.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

TEST_CASE_METHOD(FreshPrinterState, "Motion characterization: status frames reach the subjects",
                 "[characterization][motion][tune_units]") {
    using Getter = lv_subject_t* (PrinterMotionState::*)();
    struct Row {
        const char* name;
        const char* status;
        Getter subject;
        int expected;
    };
    const Row rows[] = {
        {"speed before any frame", "{}", &PrinterMotionState::get_speed_factor_subject, 100},
        {"flow before any frame", "{}", &PrinterMotionState::get_flow_factor_subject, 100},
        {"x centimm", R"({"toolhead":{"position":[150.5,200.3,10.7]}})",
         &PrinterMotionState::get_position_x_subject, 15050},
        {"y centimm", R"({"toolhead":{"position":[150.5,200.3,10.7]}})",
         &PrinterMotionState::get_position_y_subject, 20030},
        {"z centimm", R"({"toolhead":{"position":[150.5,200.3,10.7]}})",
         &PrinterMotionState::get_position_z_subject, 1070},
        {"negative position", R"({"toolhead":{"position":[-10.5,-5.2,0.0]}})",
         &PrinterMotionState::get_position_x_subject, -1050},
        {"speed percent", R"({"gcode_move":{"speed_factor":1.5}})",
         &PrinterMotionState::get_speed_factor_subject, 150},
        {"flow percent", R"({"gcode_move":{"extrude_factor":0.95}})",
         &PrinterMotionState::get_flow_factor_subject, 95},
        {"live velocity rounds", R"({"motion_report":{"live_velocity":148.6}})",
         &PrinterMotionState::get_live_velocity_subject, 149},
        {"negative Z offset microns", R"({"gcode_move":{"homing_origin":[0.0,0.0,-0.15]}})",
         &PrinterMotionState::get_gcode_z_offset_subject, -150},
        {"small Z offset microns", R"({"gcode_move":{"homing_origin":[0.0,0.0,0.025]}})",
         &PrinterMotionState::get_gcode_z_offset_subject, 25},
        // gcode_position is what G-code coordinates mean; position is before offsets.
        {"gcode x, not position",
         R"({"gcode_move":{"position":[100.0,100.0,10.0],"gcode_position":[150.5,200.3,10.7]}})",
         &PrinterMotionState::get_gcode_position_x_subject, 15050},
        {"gcode y", R"({"gcode_move":{"gcode_position":[150.5,200.3,10.7]}})",
         &PrinterMotionState::get_gcode_position_y_subject, 20030},
        {"negative gcode z", R"({"gcode_move":{"gcode_position":[-10.5,-5.2,-0.15]}})",
         &PrinterMotionState::get_gcode_position_z_subject, -15},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        PrinterStateTestAccess::reset(state);
        state.init_subjects(false);
        state.update_from_status(json::parse(row.status, nullptr, false));
        CHECK(lv_subject_get_int((state.motion_state().*row.subject)()) == row.expected);
    }
}

TEST_CASE_METHOD(FreshPrinterState, "Motion characterization: homed_axes follows the printer",
                 "[characterization][motion][homing]") {
    for (const char* axes : {"xy", "xyz", ""}) {
        state.update_from_status({{"toolhead", {{"homed_axes", axes}}}});
        CHECK(std::string(lv_subject_get_string(state.motion_state().get_homed_axes_subject())) ==
              axes);
    }
    state.update_from_status({{"motion_report", {{"live_velocity", 120.0}}}});
    state.update_from_status({{"motion_report", {{"live_velocity", 0.0}}}});
    CHECK(lv_subject_get_int(state.motion_state().get_live_velocity_subject()) == 0);
}

TEST_CASE_METHOD(FreshPrinterState, "Motion characterization: pending_z_offset_delta methods",
                 "[characterization][motion][pending_z]") {
    auto& motion = state.motion_state();
    auto* subject = motion.get_pending_z_offset_delta_subject();
    CHECK_FALSE(motion.has_pending_z_offset_adjustment());

    motion.add_pending_z_offset_delta(50);
    motion.add_pending_z_offset_delta(-20);
    CHECK(motion.get_pending_z_offset_delta() == 30);
    CHECK(motion.has_pending_z_offset_adjustment());
    CHECK(lv_subject_get_int(subject) == 30);

    motion.clear_pending_z_offset_delta();
    CHECK(motion.get_pending_z_offset_delta() == 0);
    CHECK_FALSE(motion.has_pending_z_offset_adjustment());
    CHECK(lv_subject_get_int(subject) == 0);
}

TEST_CASE_METHOD(FreshPrinterState,
                 "Motion characterization: live_position updates from motion_report",
                 "[characterization][motion][position]") {
    SECTION("stores all three axes as centimillimeters") {
        json status = {{"motion_report", {{"live_position", {150.5, 200.3, 10.7}}}}};
        state.update_from_status(status);

        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_x_subject()) == 15050);
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_y_subject()) == 20030);
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_z_subject()) == 1070);
    }

    SECTION("a malformed array leaves the subjects unchanged") {
        state.update_from_status(
            {{"motion_report", {{"live_position", {12.0, 34.0}}}}}); // too short
        state.update_from_status(
            {{"motion_report", {{"live_position", {nullptr, 34.0, 56.0}}}}}); // null element

        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_x_subject()) == 0);
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_y_subject()) == 0);
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_z_subject()) == 0);
    }

    SECTION("a frame without live_position leaves the subjects unchanged") {
        state.update_from_status({{"motion_report", {{"live_position", {12.0, 34.0, 56.0}}}}});
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_x_subject()) == 1200);

        // Delta frames omit unchanged fields; the next frame carries only
        // velocity and must not blank what the last one set.
        state.update_from_status({{"motion_report", {{"live_velocity", 42.0}}}});
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_x_subject()) == 1200);
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_y_subject()) == 3400);
        REQUIRE(lv_subject_get_int(state.motion_state().get_live_position_z_subject()) == 5600);
    }
}

TEST_CASE_METHOD(FreshPrinterState,
                 "Motion characterization: partial status updates preserve other values",
                 "[characterization][motion][partial]") {
    // Set initial values
    json initial = {
        {"toolhead", {{"position", {100.0, 200.0, 30.0}}, {"homed_axes", "xyz"}}},
        {"gcode_move",
         {{"speed_factor", 1.5}, {"extrude_factor", 0.95}, {"homing_origin", {0.0, 0.0, -0.1}}}}};
    state.update_from_status(initial);

    // Verify initial values (position in centimm)
    REQUIRE(lv_subject_get_int(state.motion_state().get_position_x_subject()) == 10000);
    REQUIRE(lv_subject_get_int(state.motion_state().get_speed_factor_subject()) == 150);

    // Update only position - other values should not change
    json partial = {{"toolhead", {{"position", {150.0, 250.0, 40.0}}}}};
    state.update_from_status(partial);

    REQUIRE(lv_subject_get_int(state.motion_state().get_position_x_subject()) == 15000);
    REQUIRE(lv_subject_get_int(state.motion_state().get_position_y_subject()) == 25000);
    REQUIRE(lv_subject_get_int(state.motion_state().get_position_z_subject()) == 4000);
    // These should be unchanged:
    REQUIRE(std::string(lv_subject_get_string(state.motion_state().get_homed_axes_subject())) ==
            "xyz");
    REQUIRE(lv_subject_get_int(state.motion_state().get_speed_factor_subject()) == 150);
    REQUIRE(lv_subject_get_int(state.motion_state().get_flow_factor_subject()) == 95);
    REQUIRE(lv_subject_get_int(state.motion_state().get_gcode_z_offset_subject()) == -100);
}

TEST_CASE_METHOD(
    FreshPrinterState,
    "A re-initialised printer state has no Z offset reading until the printer reports one",
    "[characterization][motion][zoffset][first_layer_coach]") {
    REQUIRE_FALSE(state.motion_state().z_offset_reported());
    state.update_from_status({{"gcode_move", {{"homing_origin", {0.0, 0.0, -0.12}}}}});
    REQUIRE(state.motion_state().z_offset_reported());

    // A new session (another printer, a reconnect) starts from no reading: the
    // coach must not start a run from the last printer's offset.
    state.deinit_subjects();
    state.init_subjects(false);
    CHECK_FALSE(state.motion_state().z_offset_reported());
}
