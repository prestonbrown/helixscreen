// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_discovery.h"
#include "z_offset_calibration_approach.h"

#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AxisBounds;
using helix::ProbeXYOffset;
using helix::ZOffsetCalibrationStrategy;
using helix::sensors::ProbeSensorType;
using namespace helix::zoffset_cal;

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
