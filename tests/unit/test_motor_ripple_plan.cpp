// SPDX-License-Identifier: GPL-3.0-or-later
#include "../test_helpers/script_lines.h"
#include "motor_ripple_plan.h"

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::calibration::ripple;
using Catch::Approx;

namespace {

SweepPlanInputs voron(Kinematics k = Kinematics::CoreXY) {
    SweepPlanInputs in;
    in.kinematics = k;
    in.x_min = 0.0f;
    in.x_max = 300.0f;
    in.y_min = 0.0f;
    in.y_max = 305.0f;
    in.has_xy_limits = true;
    in.probe_point = std::array<float, 3>{150.0f, 150.0f, 20.0f};
    in.max_velocity_mm_s = 500.0f;
    in.max_accel_mm_s2 = 30000.0f;
    in.current_z = 5.0f;
    in.max_z = 280.0f;
    in.minimum_cruise_ratio = 0.5f;
    return in;
}

struct Move {
    float x, y, f;
};

// The pass moves of a step: G1 lines after the first (the approach), up to M400.
std::vector<Move> passes_of(const std::string& gcode) {
    std::vector<Move> out;
    bool approach_seen = false;
    for (const auto& line : helix::test::script_lines(gcode)) {
        Move m{};
        if (std::sscanf(line.c_str(), "G1 X%f Y%f F%f", &m.x, &m.y, &m.f) == 3) {
            if (approach_seen) {
                out.push_back(m);
            }
            approach_seen = true;
        }
    }
    return out;
}

} // namespace

TEST_CASE("Cartesian steps move X alone and skip Y without a Y accelerometer", "[ripple][plan]") {
    auto in = voron(Kinematics::Cartesian);
    const auto moves = passes_of(plan_step(in, MotorId::StepperX, 100.0f).gcode);
    REQUIRE(moves.size() >= 2);
    CHECK(moves[1].y == Approx(moves[0].y));
    CHECK(moves[0].f == Approx(6000.0f));
    // A 255 mm bed caps the pass at 200 mm, so 2 s of cruise at 250 mm/s needs
    // 2.5 passes, rounded up to an even 4 to end where it began.
    in.x_max = 255.0f;
    in.probe_point = std::array<float, 3>{127.5f, 150.0f, 20.0f};
    const auto capped = plan_step(in, MotorId::StepperX, 250.0f);
    CHECK(capped.pass_mm == Approx(200.0f).margin(0.5f));
    CHECK(capped.passes == 4);
    CHECK(motors_to_measure(in).size() == 2);
    in.y_motor_measurable = false;
    CHECK(motors_to_measure(in) == std::vector<MotorId>{MotorId::StepperX});
}

TEST_CASE("begin and restore bracket the run with the printer's own limits", "[ripple][plan]") {
    auto in = voron();
    const auto begin = begin_gcode(in);
    CHECK(begin.find("SAVE_GCODE_STATE NAME=helix_ripple_sweep") != std::string::npos);
    CHECK(begin.find("SET_VELOCITY_LIMIT ACCEL=10000 MINIMUM_CRUISE_RATIO=0") != std::string::npos);
    CHECK(begin.find("G1 Z20.0") != std::string::npos);

    in.current_z = 40.0f;
    CHECK(begin_gcode(in).find("G1 Z40.0") != std::string::npos);
    in.max_z = 15.0f;
    in.current_z = 5.0f;
    CHECK(begin_gcode(in).find("G1 Z15.0") != std::string::npos);

    in = voron();
    in.max_accel_mm_s2 = 5000.0f;
    CHECK(begin_gcode(in).find("ACCEL=5000 ") != std::string::npos);

    in = voron();
    in.minimum_cruise_ratio.reset();
    in.max_accel_to_decel = 15000.0f;
    CHECK(begin_gcode(in).find("ACCEL_TO_DECEL=10000") != std::string::npos);
    CHECK(restore_gcode(in).find("ACCEL_TO_DECEL=15000") != std::string::npos);
    // A firmware reporting neither field gets no decel setting it would refuse.
    in.max_accel_to_decel = 0.0f;
    CHECK(begin_gcode(in).find("ACCEL_TO_DECEL") == std::string::npos);
    CHECK(restore_gcode(in).find("ACCEL_TO_DECEL") == std::string::npos);

    in = voron();
    const auto lines = helix::test::script_lines(restore_gcode(in));
    REQUIRE(!lines.empty());
    CHECK(lines.front() == "SET_VELOCITY_LIMIT ACCEL=30000 MINIMUM_CRUISE_RATIO=0.5");
    CHECK(lines.back() == "RESTORE_GCODE_STATE NAME=helix_ripple_sweep");
}

TEST_CASE("sweep limits stop Y at the print area on a printer with a rear service zone",
          "[ripple][plan][bounds]") {
    // A K2 just out of its brush zone still reports Y 380.
    const nlohmann::json status = {
        {"toolhead",
         {{"axis_minimum", {-4.0, -6.2, -3.0, 0.0}}, {"axis_maximum", {352.5, 380.0, 352.5, 0.0}}}},
        {"extended_zone_transform", {{"standard_y_max", 352.0}}}};
    SweepPlanInputs in;
    read_sweep_limits(status, in);
    CHECK(in.has_xy_limits);
    CHECK(in.y_max == Approx(352.0f));
    CHECK(in.x_max == Approx(352.5f));
}
