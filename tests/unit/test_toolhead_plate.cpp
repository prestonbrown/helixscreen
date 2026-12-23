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
