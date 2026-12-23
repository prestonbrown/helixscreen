// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../helix_test_fixture.h"
#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/script_lines.h"
#include "belt_settle.h"
#include "printer_motion_state.h"
#include "printer_state.h"

#include <array>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::AxisBounds;
using helix::PrinterMotionState;
using nlohmann::json;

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

// Covers PrinterMotionState parsing of toolhead.axis_minimum / axis_maximum
// into the AxisBounds struct exposed via get_axis_bounds(). The bounds feed
// the jog-clamp soft-stop in MotionPanel::jog().

namespace {

// LVGL-free harness — PrinterMotionState's bounds parsing path doesn't touch
// any subjects, so we don't need init_subjects() to exercise it.
class BoundsFixture : public HelixTestFixture {
  public:
    PrinterMotionState state;
};

} // namespace

// G-code space: machine = gcode + homing_origin

namespace {

/// A K2 Plus on community firmware just after a move out of its rear service
/// zone: Klipper still reports the widened Y envelope, 380, while the zone
/// guard's status says the print area ends at 352.
json k2_service_zone_frame() {
    return {{"toolhead",
             {{"axis_minimum", {-4.0, -6.2, -3.0, 0.0}},
              {"axis_maximum", {352.5, 380.0, 352.5, 0.0}},
              {"max_velocity", 800.0}}},
            {"extended_zone_transform", {{"standard_y_max", 352.0}, {"in_extended_zone", false}}},
            {"gcode_move", {{"homing_origin", {0.0, 0.0, 0.0, 0.0}}}}};
}

/// Every Y word of a G-code script.
std::vector<float> y_words(const std::string& gcode) {
    std::vector<float> ys;
    for (const auto& line : helix::test::script_lines(gcode)) {
        const auto at = line.find(" Y");
        if (at == std::string::npos) {
            continue;
        }
        const auto y = helix::text_io::parse_leading<float>(std::string_view(line).substr(at + 2));
        REQUIRE(y.has_value());
        ys.push_back(*y);
    }
    return ys;
}

} // namespace

TEST_CASE_METHOD(BoundsFixture, "a service-zone cap does not outlive deinit_subjects",
                 "[motion][bounds][2044]") {
    state.init_subjects(false);
    state.update_from_status(k2_service_zone_frame());
    REQUIRE(state.get_axis_bounds().y_max == Catch::Approx(352.0f));

    // The next printer's toolhead envelope arrives without a zone guard's
    // object: nothing of the previous printer's may cap it.
    state.deinit_subjects();
    state.init_subjects(false);
    state.update_from_status(
        {{"toolhead",
          {{"axis_minimum", {0.0, 0.0, 0.0, 0.0}}, {"axis_maximum", {300.0, 380.0, 300.0, 0.0}}}}});
    CHECK(state.get_axis_bounds().y_max == Catch::Approx(380.0f));
}

TEST_CASE_METHOD(BoundsFixture,
                 "belt settle laps on a K2 with a service zone stay inside the print area",
                 "[motion][bounds][belt][settle]") {
    using namespace helix::calibration;
    state.init_subjects(false);
    state.update_from_status(k2_service_zone_frame());

    // The mapping BeltTensionPanel::settle_inputs() makes.
    const AxisBounds machine = state.get_axis_bounds();
    const AxisBounds gcode = state.get_gcode_axis_bounds();
    BeltSettleInputs in;
    in.x_min = machine.x_min;
    in.x_max = machine.x_max;
    in.y_min = machine.y_min;
    in.y_max = machine.y_max;
    in.has_xy_limits = machine.has_x && machine.has_y;
    in.probe_point = std::array<float, 3>{175.0f, 175.0f, 20.0f};
    in.origin_x = machine.x_min - gcode.x_min;
    in.origin_y = machine.y_min - gcode.y_min;
    in.origin_z = machine.z_min - gcode.z_min;
    in.max_velocity_mm_s = 800.0f;

    const auto plan = plan_belt_settle(in);
    REQUIRE(plan.refusal == BeltSettleRefusal::NONE);
    const auto ys = y_words(plan.gcode);
    REQUIRE_FALSE(ys.empty());
    for (const float y : ys) {
        CHECK(y <= 352.0f - plan.inset_y_mm + 0.05f);
    }
}
