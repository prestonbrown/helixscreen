// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "jog_coalescer.h"
#include "moonraker_motion_api.h"
#include "motion_presets.h"

#include <iterator>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::AxisBounds;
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

TEST_CASE("clamp_z_down_to_floor keeps a lowered nozzle above a part", "[motion][presets][lift]") {
    CHECK(helix::clamp_z_down_to_floor(20.0, 5.0, true, 38.0) == Catch::Approx(43.0));
    CHECK(helix::clamp_z_down_to_floor(50.0, 5.0, true, 38.0) == Catch::Approx(50.0));
    CHECK(helix::clamp_z_down_to_floor(0.0, 5.0, false, std::nullopt) == Catch::Approx(0.0));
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
