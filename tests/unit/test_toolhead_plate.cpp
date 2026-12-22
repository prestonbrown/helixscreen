// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolhead_plate.cpp
 * @brief plan_toolhead_plate(): where the plate, crosshair and Z bar land in the canvas.
 *
 * Run with: ./build/bin/helix-tests "[toolhead][plate]"
 */

#include "src/ui/panel_widgets/toolhead_plate.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using Catch::Approx;

namespace {

ToolheadPlateInput square_bed(int box_w, int box_h) {
    ToolheadPlateInput in;
    in.box_w = box_w;
    in.box_h = box_h;
    in.inset_px = 2;
    in.bar_w_px = 6;
    in.gap_px = 4;
    in.bed = {200.0f, 200.0f, 0.0f, 0.0f};
    in.homed = true;
    in.has_z_range = true;
    in.z_min_mm = 0.0f;
    in.z_max_mm = 100.0f;
    return in;
}

} // namespace

TEST_CASE("toolhead plate: the plate keeps the bed's aspect and the Z bar stands beside it",
          "[toolhead][plate]") {
    // A wide canvas: the plate is as tall as the box allows, square for a square bed.
    auto in = square_bed(200, 100);
    const auto g = plan_toolhead_plate(in);
    REQUIRE(g.has_room);
    CHECK(g.plate.w == Approx(96.0f));
    CHECK(g.plate.h == Approx(96.0f));
    CHECK(g.z_bar.x == Approx(g.plate.x + g.plate.w + 4.0f));
    CHECK(g.z_bar.h == Approx(g.plate.h));
    CHECK(g.z_bar.w == Approx(6.0f));
    // The plate and the bar are centered as one group.
    CHECK(g.plate.x + (g.z_bar.x + g.z_bar.w - g.plate.x) / 2.0f == Approx(100.0f));

    // A rectangular bed keeps its ratio.
    in.bed = {300.0f, 150.0f, 0.0f, 0.0f};
    const auto wide = plan_toolhead_plate(in);
    CHECK(wide.plate.w == Approx(wide.plate.h * 2.0f));
}

TEST_CASE("toolhead plate: the crosshair follows the position with Y flipped",
          "[toolhead][plate]") {
    struct Row {
        const char* name;
        float bed_min; // of a 200 mm square bed
        float x, y;
        float across, down; // of the plate
    };
    const Row rows[] = {
        {"origin", 0.0f, 0.0f, 0.0f, 0.0f, 1.0f},
        {"far corner", 0.0f, 200.0f, 200.0f, 1.0f, 0.0f},
        {"middle", 0.0f, 100.0f, 100.0f, 0.5f, 0.5f},
        {"off the bed, held on its edge", 0.0f, -50.0f, 999.0f, 0.0f, 0.0f},
        {"center-origin bed", -100.0f, 0.0f, 0.0f, 0.5f, 0.5f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto in = square_bed(200, 100);
        in.bed = {200.0f, 200.0f, row.bed_min, row.bed_min};
        in.circular = row.bed_min < 0.0f;
        in.x_mm = row.x;
        in.y_mm = row.y;
        const auto g = plan_toolhead_plate(in);
        REQUIRE(g.show_crosshair);
        CHECK(g.circular == in.circular);
        CHECK(g.cross_x == Approx(g.plate.x + g.plate.w * row.across));
        CHECK(g.cross_y == Approx(g.plate.y + g.plate.h * row.down));
    }
}

TEST_CASE("toolhead plate: Z fills the bar, clamped, from the side the kinematics set",
          "[toolhead][plate]") {
    struct Row {
        const char* name;
        bool homed, has_range;
        float z, fill;
    };
    const Row rows[] = {
        {"part way", true, true, 25.0f, 0.25f}, {"above the range", true, true, 400.0f, 1.0f},
        {"below it", true, true, -3.0f, 0.0f},  {"no Z range", true, false, 25.0f, 0.0f},
        {"unhomed", false, true, 50.0f, 0.0f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto in = square_bed(200, 100);
        in.homed = row.homed;
        in.has_z_range = row.has_range;
        in.z_mm = row.z;
        const auto g = plan_toolhead_plate(in);
        CHECK(g.has_room);
        CHECK(g.show_crosshair == row.homed);
        CHECK(g.z_fraction == Approx(row.fill));
    }

    auto in = square_bed(200, 100);
    CHECK_FALSE(plan_toolhead_plate(in).fill_from_top);
    in.bed_moves = true;
    CHECK(plan_toolhead_plate(in).fill_from_top);
}

TEST_CASE("toolhead plate: a canvas with no room for the plate draws nothing",
          "[toolhead][plate]") {
    CHECK_FALSE(plan_toolhead_plate(square_bed(12, 100)).has_room);
    CHECK_FALSE(plan_toolhead_plate(square_bed(200, 4)).has_room);
    CHECK(plan_toolhead_plate(square_bed(40, 40)).has_room);
}
