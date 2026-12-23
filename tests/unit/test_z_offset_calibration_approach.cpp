// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_discovery.h"
#include "z_offset_calibration_approach.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AxisBounds;
using helix::ProbeXYOffset;
using helix::ZOffsetCalibrationStrategy;
using helix::sensors::ProbeSensorType;
using namespace helix::zoffset_cal;
using json = nlohmann::json;

namespace {

AxisBounds bounds(float x_min, float x_max, float y_min, float y_max, float z_max = 300.0f) {
    AxisBounds b;
    b.x_min = x_min;
    b.x_max = x_max;
    b.y_min = y_min;
    b.y_max = y_max;
    b.z_min = 0.0f;
    b.z_max = z_max;
    b.has_x = true;
    b.has_y = true;
    b.has_z = true;
    return b;
}

} // namespace

TEST_CASE("Z-offset approach: homes if needed, then puts the reading point over the plate center",
          "[zoffset_center]") {
    using R = ReadingPoint;
    struct Row {
        const char* name;
        bool homed;
        AxisBounds plate, travel;
        std::optional<ProbeXYOffset> offset;
        R point;
        const char* gcode;
    };
    // A 350mm plate in travel that runs past it on the right.
    const AxisBounds plate = bounds(0.0f, 350.0f, 0.0f, 350.0f);
    const AxisBounds travel = bounds(-2.0f, 360.0f, -2.0f, 352.0f);
    const ProbeXYOffset probe{-40.0, -10.0};
    const char* center = "G90\nG1 Z5.0 F600\nG1 X175.0 Y175.0 F6000\n";
    const Row rows[] = {
        {"homed", true, plate, travel, std::nullopt, R::Nozzle, center},
        {"unhomed", false, plate, travel, std::nullopt, R::Nozzle,
         "G28\nG90\nG1 Z5.0 F600\nG1 X175.0 Y175.0 F6000\n"},
        {"plate center, not travel center", true, bounds(20.0f, 220.0f, 10.0f, 210.0f), travel,
         std::nullopt, R::Nozzle, "G90\nG1 Z5.0 F600\nG1 X120.0 Y110.0 F6000\n"},
        // probe = nozzle + offset, so the nozzle sits at center - offset.
        {"probe reading", true, plate, travel, probe, R::Probe,
         "G90\nG1 Z5.0 F600\nG1 X215.0 Y185.0 F6000\n"},
        {"nozzle reading ignores the offset", true, plate, travel, probe, R::Nozzle, center},
        {"unknown probe offset", true, plate, travel, std::nullopt, R::Probe, center},
        {"clamped inside travel", true, bounds(0.0f, 220.0f, 0.0f, 220.0f),
         bounds(0.0f, 230.0f, 0.0f, 230.0f), ProbeXYOffset{-150.0, 200.0}, R::Probe,
         "G90\nG1 Z5.0 F600\nG1 X230.0 Y0.0 F6000\n"},
        {"short Z axis", true, plate, bounds(0.0f, 350.0f, 0.0f, 350.0f, 3.0f), std::nullopt,
         R::Nozzle, "G90\nG1 Z2.9 F600\nG1 X175.0 Y175.0 F6000\n"},
        {"unknown plate, homed", true, {}, {}, std::nullopt, R::Nozzle, ""},
        {"unknown plate, unhomed", false, {}, {}, std::nullopt, R::Nozzle, "G28\n"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ApproachInputs in;
        in.all_homed = row.homed;
        in.plate = row.plate;
        in.gcode_travel = row.travel;
        in.probe_offset = row.offset;
        in.point = row.point;
        const auto a = calibration_approach(in);
        CHECK(a.gcode == row.gcode);
        CHECK(a.nozzle.has_value() == row.plate.has_x);
        // The edge margin is below the G-code's one decimal.
        if (row.travel.has_x && a.nozzle) {
            CHECK(*a.nozzle->x <= row.travel.x_max - 0.01);
            CHECK(*a.nozzle->y >= row.travel.y_min + 0.01);
        }
    }
}

TEST_CASE("Z-offset run strategy: a scanning probe runs its own calibration on a firmware-managed "
          "printer",
          "[zoffset_center][eddy]") {
    using S = ZOffsetCalibrationStrategy;
    for (const auto t :
         {ProbeSensorType::EDDY_CURRENT, ProbeSensorType::BEACON, ProbeSensorType::CARTOGRAPHER}) {
        CHECK(is_scanning_probe(t));
        CHECK(run_strategy(S::FIRMWARE_MANAGED, t) == S::PROBE_CALIBRATE);
        CHECK(run_strategy(S::PROBE_CALIBRATE, t) == S::PROBE_CALIBRATE);
        CHECK(run_strategy(S::ENDSTOP, t) == S::ENDSTOP);
    }
    for (const auto t :
         {ProbeSensorType::STANDARD, ProbeSensorType::BLTOUCH, ProbeSensorType::PRTOUCH_V2,
          ProbeSensorType::LOADCELL, ProbeSensorType::TAP, ProbeSensorType::KLICKY}) {
        CHECK_FALSE(is_scanning_probe(t));
        CHECK(run_strategy(S::FIRMWARE_MANAGED, t) == S::FIRMWARE_MANAGED);
    }
}

TEST_CASE("PrinterDiscovery: the probe XY offset comes from the probe's config section",
          "[zoffset_center]") {
    struct Row {
        const char* name;
        std::vector<json> parses; // in order
        bool clear;               // then clear()
        std::optional<ProbeXYOffset> offset;
    };
    const json probe = {{"probe", {{"x_offset", -40.0}, {"y_offset", -10.0}}}};
    const Row rows[] = {
        {"[probe]", {probe}, false, ProbeXYOffset{-40.0, -10.0}},
        {"[bltouch], one axis set",
         {{{"bltouch", {{"x_offset", 25.5}}}}},
         false,
         ProbeXYOffset{25.5, 0.0}},
        {"named [probe_eddy_current]",
         {{{"probe_eddy_current btt", {{"y_offset", 18.0}}}}},
         false,
         ProbeXYOffset{0.0, 18.0}},
        {"Kalico [dockable_probe]",
         {{{"dockable_probe", {{"x_offset", 0.0}, {"y_offset", 25.0}}}}},
         false,
         ProbeXYOffset{0.0, 25.0}},
        {"RevH [beacon] with its accelerometer",
         {{{"beacon",
            {{"x_offset", 0.0},
             {"y_offset", 20.0},
             {"accel_scale", "2g"},
             {"accel_axes_map", "x,y,z"}}}}},
         false,
         ProbeXYOffset{0.0, 20.0}},
        {"no probe section", {{{"stepper_x", {{"position_max", 235.0}}}}}, false, std::nullopt},
        {"a later parse without a probe", {probe, json::object()}, false, std::nullopt},
        {"clear(): a different printer starts unknown", {probe}, true, std::nullopt},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::PrinterDiscovery hw;
        for (const auto& config : row.parses) {
            hw.parse_probe_xy_offset(config);
        }
        if (row.clear) {
            hw.clear();
        }
        const auto got = hw.probe_xy_offset();
        REQUIRE(got.has_value() == row.offset.has_value());
        if (got) {
            CHECK(got->x == Catch::Approx(row.offset->x));
            CHECK(got->y == Catch::Approx(row.offset->y));
        }
    }
}

TEST_CASE("Z-offset tool gate: another tool than the probe's reference asks, or is refused",
          "[zoffset_cal][reference_tool]") {
    using S = ZOffsetCalibrationStrategy;
    using G = ToolGate;
    struct Row {
        S strategy;
        std::optional<int> reference;
        int active;
        bool required; // the probe rides the reference tool's head
        G gate;
    };
    const Row rows[] = {
        {S::PROBE_CALIBRATE, 0, 0, false, G::Proceed},
        {S::PROBE_CALIBRATE, 0, 2, false, G::ConfirmFirst},
        {S::ENDSTOP, 0, 1, false, G::ConfirmFirst},
        {S::PROBE_CALIBRATE, 0, -1, false, G::ConfirmFirst}, // unknown tool
        {S::PROBE_CALIBRATE, std::nullopt, -1, false, G::Proceed},
        {S::PROBE_CALIBRATE, std::nullopt, 3, false, G::Proceed},
        // A firmware-managed printer runs no calibrate command of ours.
        {S::FIRMWARE_MANAGED, 0, 2, false, G::Proceed},
        {S::PROBE_CALIBRATE, 0, 0, true, G::Proceed},
        {S::PROBE_CALIBRATE, 0, 1, true, G::Refuse},
        {S::PROBE_CALIBRATE, 0, -1, true, G::Refuse},
        {S::FIRMWARE_MANAGED, 0, 1, true, G::Proceed},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.strategy), row.reference.value_or(-1), row.active,
                row.required);
        CHECK(reference_tool_gate(row.strategy, row.reference, row.active, row.required) ==
              row.gate);
    }
}

TEST_CASE("Z-offset calibration command: strategy and probe pick the command and reading point",
          "[zoffset_center]") {
    const auto check = [](ZOffsetCalibrationStrategy strategy, ProbeSensorType type,
                          const std::string& gcode, ReadingPoint point,
                          const std::string& chip = "btt") {
        const auto cmd = calibration_command(strategy, type, chip);
        CHECK(cmd.gcode == gcode);
        CHECK(cmd.point == point);
    };
    using S = ZOffsetCalibrationStrategy;
    check(S::PROBE_CALIBRATE, ProbeSensorType::STANDARD, "PROBE_CALIBRATE", ReadingPoint::Probe);
    check(S::PROBE_CALIBRATE, ProbeSensorType::BLTOUCH, "PROBE_CALIBRATE", ReadingPoint::Probe);
    check(S::PROBE_CALIBRATE, ProbeSensorType::CARTOGRAPHER, "CARTOGRAPHER_SCAN_CALIBRATE",
          ReadingPoint::Nozzle);
    check(S::PROBE_CALIBRATE, ProbeSensorType::BEACON, "BEACON_CALIBRATE", ReadingPoint::Nozzle);
    check(S::PROBE_CALIBRATE, ProbeSensorType::EDDY_CURRENT,
          "PROBE_EDDY_CURRENT_CALIBRATE CHIP=btt_eddy", ReadingPoint::Nozzle, "btt_eddy");
    check(S::ENDSTOP, ProbeSensorType::EDDY_CURRENT, "Z_ENDSTOP_CALIBRATE", ReadingPoint::Nozzle);
    check(S::ENDSTOP, ProbeSensorType::BLTOUCH, "Z_ENDSTOP_CALIBRATE", ReadingPoint::Nozzle);
    check(S::FIRMWARE_MANAGED, ProbeSensorType::STANDARD, "", ReadingPoint::Nozzle);
}
