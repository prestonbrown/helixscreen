// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"

#include "../test_helpers/measured_grids.h"
#include "grid_layout.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Widgets here are single-track, so searches and growth step by 1 (kStep), as for a widget that
// declares half-cell support. The whole-cell step is covered in test_grid_half_cell_placement.cpp.
constexpr int kStep = 1;
constexpr GridDimensions kGrid6x4{6, 4};

TEST_CASE("GridLayout remove and clear free cells", "[grid_layout][remove][clear]") {
    GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
    grid.place({"w1", 0, 0, 2, 2});
    grid.place({"w2", 2, 0, 2, 2});

    CHECK_FALSE(grid.remove("nonexistent"));
    REQUIRE(grid.remove("w1"));
    REQUIRE(grid.placements().size() == 1);
    CHECK(grid.placements()[0].widget_id == "w2");
    CHECK(grid.can_place(0, 0, 2, 2));

    grid.clear();
    CHECK(grid.placements().empty());
    CHECK(grid.can_place(0, 0, 6, 4));
}

// Auto-placement gives every widget its declared minimum first, so widget count is maximized, and
// only then grows anything back toward its authored default (#1216).

TEST_CASE("GridLayout grow_once grows right, then left, then up, within free space and target",
          "[grid_layout][grow][1216]") {
    const struct {
        const char* name;
        std::vector<GridPlacement> placed; // the first one grows
        int target;
        std::vector<GridPlacement> after; // its shape after each successful step
    } rows[] = {
        {"right first", {{"w", 2, 1, 1, 1}}, 2, {{"w", 2, 1, 2, 1}}},
        // Bottom-right is where bottom-packing puts the first auto-placed widget.
        {"left then up at the edge",
         {{"w", 5, 3, 1, 1}},
         2,
         {{"w", 4, 3, 2, 1}, {"w", 4, 2, 2, 2}}},
        {"occupied neighbors",
         {{"w", 0, 0, 1, 1}, {"right", 1, 0, 1, 1}, {"below", 0, 1, 1, 1}},
         4,
         {}},
        {"already at the target", {{"w", 0, 0, 2, 2}}, 2, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
        for (const auto& p : row.placed) {
            REQUIRE(grid.place(p));
        }
        for (const auto& want : row.after) {
            REQUIRE(grid.grow_once("w", row.target, row.target, kStep, kStep));
            const auto* p = grid.find_placement("w");
            REQUIRE(p);
            CHECK(p->col == want.col);
            CHECK(p->row == want.row);
            CHECK(p->colspan == want.colspan);
            CHECK(p->rowspan == want.rowspan);
        }
        if (row.after.empty()) {
            const GridPlacement before = row.placed[0];
            CHECK_FALSE(grid.grow_once("w", row.target, row.target, kStep, kStep));
            CHECK(grid.find_placement("w")->colspan == before.colspan);
            CHECK(grid.find_placement("w")->rowspan == before.rowspan);
        }
    }
    CHECK_FALSE(GridLayout(UiBreakpoint::Micro, kGrid6x4).grow_once("nobody", 4, 4, kStep, kStep));
}

TEST_CASE("GridLayout grow_to_targets: round-robin, not first-come", "[grid_layout][grow][1216]") {
    // One row of slack shared by two widgets that both want it: each gets a step in turn.
    GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
    REQUIRE(grid.place({"pad0", 0, 0, 6, 1}));
    REQUIRE(grid.place({"pad1", 0, 1, 6, 1}));
    REQUIRE(grid.place({"a", 0, 3, 1, 1}));
    REQUIRE(grid.place({"b", 1, 3, 1, 1}));

    CHECK(grid.grow_to_targets({{"a", 1, 2, kStep, kStep}, {"b", 1, 2, kStep, kStep}}) > 0);

    CHECK(grid.find_placement("a")->rowspan == 2);
    CHECK(grid.find_placement("b")->rowspan == 2);
}

// Track counts from MEASURED content boxes, which are what get_dimensions() divides.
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
