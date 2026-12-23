// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jog_coalescer.h"
#include "moonraker_motion_api.h"
#include "motion_presets.h"

#include <iterator>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::AxisBounds;
using helix::circular_bed_kinematics;
using helix::motion_preset_target;
using helix::MotionPreset;

namespace {

AxisBounds known_bounds(float x_min, float x_max, float y_min, float y_max) {
    AxisBounds b;
    b.x_min = x_min;
    b.x_max = x_max;
    b.y_min = y_min;
    b.y_max = y_max;
    b.has_x = true;
    b.has_y = true;
    b.has_z = true;
    return b;
}

struct PresetPoint {
    MotionPreset preset;
    double x;
    double y;
};

/// Assert every preset lands on its exact position and never commands Z.
void check_grid(const PresetPoint* points, size_t count, const AxisBounds& bounds, bool circular) {
    for (size_t i = 0; i < count; ++i) {
        const auto target = motion_preset_target(points[i].preset, bounds, circular);
        CAPTURE(i, circular);
        REQUIRE(target.has_value());
        CHECK(target->x == Catch::Approx(points[i].x).margin(1e-4));
        CHECK(target->y == Catch::Approx(points[i].y).margin(1e-4));
        CHECK_FALSE(target->z.has_value());
    }
}

constexpr double kCornerReach100 = 63.63961030678928; // 90 * sqrt(0.5) on r=100

} // namespace

TEST_CASE("motion presets on a centre-origin bed", "[motion][presets]") {
    const auto bounds = known_bounds(-100, 100, -100, 100);
    // 10% of the 200 mm span is 20 mm in from each edge.
    const PresetPoint grid[] = {
        {MotionPreset::RearLeft, -80, 80},   {MotionPreset::Rear, 0, 80},
        {MotionPreset::RearRight, 80, 80},   {MotionPreset::Left, -80, 0},
        {MotionPreset::Center, 0, 0},        {MotionPreset::Right, 80, 0},
        {MotionPreset::FrontLeft, -80, -80}, {MotionPreset::Front, 0, -80},
        {MotionPreset::FrontRight, 80, -80},
    };
    check_grid(grid, std::size(grid), bounds, false);
}

TEST_CASE("motion presets on a circular bed sit on the inscribed circle", "[motion][presets]") {
    const auto bounds = known_bounds(-100, 100, -100, 100);
    // Rim presets at 90% of the 100 mm radius; diagonals at 45 degrees, not
    // on the bounding square's corners where the round bed has ended.
    const PresetPoint grid[] = {
        {MotionPreset::RearLeft, -kCornerReach100, kCornerReach100},
        {MotionPreset::Rear, 0, 90},
        {MotionPreset::RearRight, kCornerReach100, kCornerReach100},
        {MotionPreset::Left, -90, 0},
        {MotionPreset::Center, 0, 0},
        {MotionPreset::Right, 90, 0},
        {MotionPreset::FrontLeft, -kCornerReach100, -kCornerReach100},
        {MotionPreset::Front, 0, -90},
        {MotionPreset::FrontRight, kCornerReach100, -kCornerReach100},
    };
    check_grid(grid, std::size(grid), bounds, true);

    // The circular flag is the only difference: the same bounds on a
    // rectangular reading put Front at the inset row, not at 90% radius.
    const auto front = motion_preset_target(MotionPreset::Front, bounds, false);
    REQUIRE(front.has_value());
    CHECK(front->y == Catch::Approx(-80.0).margin(1e-4));
}

TEST_CASE("motion presets refuse unknown or degenerate bounds", "[motion][presets]") {
    AxisBounds unknown_x = known_bounds(0, 235, 0, 235);
    unknown_x.has_x = false;
    CHECK_FALSE(motion_preset_target(MotionPreset::Center, unknown_x, false).has_value());
    CHECK_FALSE(motion_preset_target(MotionPreset::RearRight, unknown_x, true).has_value());

    AxisBounds unknown_y = known_bounds(0, 235, 0, 235);
    unknown_y.has_y = false;
    CHECK_FALSE(motion_preset_target(MotionPreset::Front, unknown_y, false).has_value());

    AxisBounds degenerate = known_bounds(100, 100, 0, 235);
    CHECK_FALSE(motion_preset_target(MotionPreset::Center, degenerate, false).has_value());

    AxisBounds inverted = known_bounds(200, 100, 0, 235);
    CHECK_FALSE(motion_preset_target(MotionPreset::Center, inverted, true).has_value());
}

TEST_CASE("circular_bed_kinematics names the round-bed machines", "[motion][presets]") {
    CHECK(circular_bed_kinematics("delta"));
    CHECK(circular_bed_kinematics("rotary_delta"));
    CHECK_FALSE(circular_bed_kinematics("cartesian"));
    CHECK_FALSE(circular_bed_kinematics("corexy"));
    CHECK_FALSE(circular_bed_kinematics(""));
}

TEST_CASE("motion presets aim at the plate, not axis overtravel", "[motion][presets]") {
    // Snapmaker U1: Y travels to 335 but the plate ends at 270; the tool docks
    // fill the rest. homing_origin (-0.088928, -0.016043) shifts G-code space.
    const AxisBounds machine = known_bounds(0, 271, 0, 335);
    const AxisBounds gcode = known_bounds(0.088928f, 271.088928f, 0.016043f, 335.016043f);
    BuildVolume vol;
    vol.plate_x_min = 3;
    vol.plate_x_max = 267;
    vol.plate_y_min = 3;
    vol.plate_y_max = 267;

    const AxisBounds area = helix::preset_area(machine, gcode, vol);
    CHECK(area.x_min == Catch::Approx(3.088928).margin(1e-4));
    CHECK(area.x_max == Catch::Approx(267.088928).margin(1e-4));
    CHECK(area.y_min == Catch::Approx(3.016043).margin(1e-4));
    CHECK(area.y_max == Catch::Approx(267.016043).margin(1e-4));

    const auto rear_left = motion_preset_target(MotionPreset::RearLeft, area, false);
    REQUIRE(rear_left.has_value());
    CHECK(*rear_left->x == Catch::Approx(29.488928).margin(1e-4));
    CHECK(*rear_left->y == Catch::Approx(240.616043).margin(1e-4));
}

TEST_CASE("preset area falls back to travel and never exceeds it", "[motion][presets]") {
    const struct {
        const char* name;
        bool travel_known;
        int plate_x_min, plate_x_max, plate_y_min, plate_y_max; // all 0: no plate declared
        float x_min, x_max, y_min, y_max;
    } rows[] = {
        {"no plate declared", true, 0, 0, 0, 0, 0, 235, 0, 235},
        {"plate wider than travel", true, -10, 250, 5, 230, 0, 235, 5, 230},
        {"unknown travel", false, 3, 200, 3, 200, 0, 0, 0, 0},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        AxisBounds travel = known_bounds(0, 235, 0, 235);
        travel.has_y = r.travel_known;
        BuildVolume vol;
        vol.plate_x_min = r.plate_x_min;
        vol.plate_x_max = r.plate_x_max;
        vol.plate_y_min = r.plate_y_min;
        vol.plate_y_max = r.plate_y_max;
        const AxisBounds area = helix::preset_area(travel, travel, vol);
        CHECK(area.has_y == r.travel_known);
        if (r.travel_known) {
            CHECK(area.x_min == r.x_min);
            CHECK(area.x_max == r.x_max);
            CHECK(area.y_min == r.y_min);
            CHECK(area.y_max == r.y_max);
        }
    }
}

TEST_CASE("plate_rear_park centres in X and sits inside the rear of the plate",
          "[motion][presets]") {
    const auto park = helix::plate_rear_park(known_bounds(0, 235, 0, 235));
    REQUIRE(park.has_value());
    CHECK(*park->x == Catch::Approx(117.5));
    CHECK(*park->y == Catch::Approx(225.0));
    CHECK_FALSE(park->z.has_value());

    // Never past the plate, even when it is shallower than the margin allows.
    const auto shallow = helix::plate_rear_park(known_bounds(0, 100, 50, 60));
    REQUIRE(shallow.has_value());
    CHECK(*shallow->y == Catch::Approx(55.0));

    AxisBounds unknown = known_bounds(0, 235, 0, 235);
    unknown.has_y = false;
    CHECK_FALSE(helix::plate_rear_park(unknown).has_value());
}

TEST_CASE("bed map touch maps to the plate point, clamped to its shape", "[motion][bed_map]") {
    const AxisBounds offset = known_bounds(10, 210, 20, 120); // fills 300x150, scale 1.5
    const AxisBounds square = known_bounds(0, 200, 0, 200);   // 100px letterbox in 400x200
    const AxisBounds round = known_bounds(-100, 100, -100, 100);
    const struct {
        const char* name;
        AxisBounds area;
        int view_w, view_h, touch_x, touch_y;
        bool circular;
        double x, y;
    } rows[] = {
        {"top left is the rear", offset, 300, 150, 0, 0, false, 10, 120},
        {"middle", offset, 300, 150, 150, 75, false, 110, 70},
        {"bottom right is the front", offset, 300, 150, 300, 150, false, 210, 20},
        {"in the letterbox", square, 400, 200, 10, 100, false, 0, 100},
        {"off the corner", square, 400, 200, -50, 500, false, 0, 0},
        {"round bed corner pulls in to the rim", round, 200, 200, 200, 0, true, 70.7106781,
         70.7106781},
        {"inside the radius", round, 200, 200, 150, 100, true, 50, 0},
        {"rectangular bed reaches the corner", round, 200, 200, 200, 0, false, 100, 100},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto mapper = helix::bed_map_mapper(r.area, r.view_w, r.view_h);
        const auto target = helix::bed_map_target(r.touch_x, r.touch_y, mapper, r.area, r.circular);
        REQUIRE(target.has_value());
        CHECK(*target->x == Catch::Approx(r.x).margin(1e-4));
        CHECK(*target->y == Catch::Approx(r.y).margin(1e-4));
        CHECK_FALSE(target->z.has_value());
    }

    AxisBounds unknown = square;
    unknown.has_x = false;
    const auto mapper = helix::bed_map_mapper(square, 200, 200);
    CHECK_FALSE(helix::bed_map_target(100, 100, mapper, unknown, false).has_value());
}

TEST_CASE("plate_lift decides the lift floor", "[motion][presets][lift]") {
    using Kind = helix::PlateLift::Kind;
    const auto expect_lift = [](const helix::PlateLift& lift, double z) {
        CHECK(lift.kind == Kind::Lift);
        CHECK(lift.z == Catch::Approx(z));
    };

    expect_lift(helix::plate_lift(0.2, 5.0, 300.0, std::nullopt), 5.0);
    CHECK(helix::plate_lift(6.0, 5.0, 300.0, std::nullopt).kind == Kind::None);
    CHECK(helix::plate_lift(5.0 - 1e-7, 5.0, 300.0, std::nullopt).kind == Kind::None);
    CHECK(helix::plate_lift(5.0, 5.0, 250.0, std::nullopt).kind == Kind::None);
    CHECK(helix::plate_lift(12.0, 5.0, 250.0, std::nullopt).kind == Kind::None);

    // A part on the bed raises the floor by its height.
    expect_lift(helix::plate_lift(0.2, 5.0, 300.0, 38.0), 43.0);
    CHECK(helix::plate_lift(45.0, 5.0, 300.0, 38.0).kind == Kind::None);

    // The floor is capped at z_max while z_max still clears the part by the minimum.
    expect_lift(helix::plate_lift(0.2, 5.0, 40.0, 38.0), 40.0);
    CHECK(helix::plate_lift(0.2, 5.0, 38.5, 38.0).kind == Kind::Refuse);

    // With nothing on the bed a short travel caps the clearance and never refuses.
    expect_lift(helix::plate_lift(0.2, 5.0, 3.0, std::nullopt), 3.0);
    expect_lift(helix::plate_lift(1.0, 5.0, 3.0, std::nullopt), 3.0);
    CHECK(helix::plate_lift(3.0, 5.0, 3.0, std::nullopt).kind == Kind::None);
}

TEST_CASE("clamp_z_down_to_floor keeps a lowered nozzle above a part", "[motion][presets][lift]") {
    CHECK(helix::clamp_z_down_to_floor(20.0, 5.0, true, 38.0) == Catch::Approx(43.0));
    CHECK(helix::clamp_z_down_to_floor(50.0, 5.0, true, 38.0) == Catch::Approx(50.0));
    CHECK(helix::clamp_z_down_to_floor(0.0, 5.0, false, std::nullopt) == Catch::Approx(0.0));
}

TEST_CASE("clamp_z_down_to_floor floors an occupied bed of unknown height at the clearance",
          "[motion][presets][lift]") {
    CHECK(helix::clamp_z_down_to_floor(0.0, 5.0, true, std::nullopt) == Catch::Approx(5.0));
    CHECK(helix::clamp_z_down_to_floor(12.0, 5.0, true, std::nullopt) == Catch::Approx(12.0));
    CHECK(helix::plate_z_floor(5.0, std::nullopt) == Catch::Approx(5.0));
    CHECK(helix::plate_z_floor(5.0, 38.0) == Catch::Approx(43.0));
}

TEST_CASE("bed map guides span the plate, or the chord of a round one", "[motion][bed_map]") {
    // Rectangular: edge to edge wherever the line sits.
    CHECK(helix::bed_map_guide_half_span(0.0f, 100.0f, false) == Catch::Approx(100.0f));
    CHECK(helix::bed_map_guide_half_span(80.0f, 100.0f, false) == Catch::Approx(100.0f));
    // Circular: the chord at that offset from the centre.
    CHECK(helix::bed_map_guide_half_span(0.0f, 100.0f, true) == Catch::Approx(100.0f));
    CHECK(helix::bed_map_guide_half_span(60.0f, 100.0f, true) == Catch::Approx(80.0f));
    CHECK(helix::bed_map_guide_half_span(-60.0f, 100.0f, true) == Catch::Approx(80.0f));
    // A head off the round plate draws no guide rather than a NaN.
    CHECK(helix::bed_map_guide_half_span(120.0f, 100.0f, true) == 0.0f);
}
