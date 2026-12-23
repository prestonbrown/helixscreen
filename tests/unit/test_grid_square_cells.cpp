// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Track counts from MEASURED content boxes, which are what get_dimensions() divides.

#include "ui_breakpoint.h"

#include "../test_helpers/measured_grids.h"
#include "grid_layout.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::GridDimensions;
using helix::GridLayout;

namespace {

using Geometry = helix::test::MeasuredGrid;
const std::vector<Geometry>& kMeasured = helix::test::kMeasuredGrids;

UiBreakpoint bp_of(const Geometry& g) {
    return breakpoint_for(std::min(g.panel_w, g.panel_h));
}

GridDimensions dims_of(const Geometry& g) {
    return GridLayout::get_dimensions(bp_of(g), g.content_w, g.content_h);
}

} // namespace

TEST_CASE("square cells: the shipped grids match the design table", "[grid_layout][square]") {
    for (const auto& g : kMeasured) {
        auto d = dims_of(g);
        INFO(g.name << " content " << g.content_w << "x" << g.content_h);
        CHECK(d.cols == g.cols);
        CHECK(d.rows == g.rows);
    }
}

TEST_CASE("square cells: clamps, an unmeasured box and the nearest whole cell",
          "[grid_layout][square]") {
    constexpr int kMin = GridLayout::kMinTracks;
    constexpr int kMax = GridLayout::kMaxTracks;
    const struct {
        const char* name;
        UiBreakpoint bp;
        int w, h, cols, rows;
    } rows[] = {
        {"tiny", UiBreakpoint::Medium, 1, 1, kMin, kMin},
        {"huge", UiBreakpoint::Micro, 100000, 100000, kMax, kMax},
        {"not laid out yet", UiBreakpoint::Medium, 0, 0, kMin, kMin},
        {"inverted area", UiBreakpoint::Medium, -800, -480, kMin, kMin},
        // 264px is 3.88 of Micro's 68px cells: four cells, not the three that fit.
        {"nearest whole cell", UiBreakpoint::Micro, 264, 264, 8, 8},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto d = GridLayout::get_dimensions(row.bp, row.w, row.h);
        CHECK(d.cols == row.cols);
        CHECK(d.rows == row.rows);
    }
}
