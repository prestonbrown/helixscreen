// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_fixtures.h"
#include "active_theme.h"
#include "grid_layout.h"
#include "panel_widget.h"
#include "panel_widget_registry.h"

#include <algorithm>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Widgets here are single-track, so searches and growth step by 1 (kStep), as for a widget that
// declares half-cell support. The whole-cell step is covered in test_grid_half_cell_placement.cpp.
constexpr int kStep = 1;
constexpr GridDimensions kGrid6x4{6, 4};

TEST_CASE("GridLayout descriptors hold one FR entry per track and an end mark",
          "[grid_layout][descriptor]") {
    for (int n : {-3, 0, 6, 17}) {
        for (const auto& dsc : {GridLayout::make_col_dsc(n), GridLayout::make_row_dsc(n)}) {
            CAPTURE(n);
            const auto tracks = static_cast<size_t>(std::max(n, 0));
            REQUIRE(dsc.size() == tracks + 1);
            for (size_t i = 0; i < tracks; ++i) {
                CHECK(dsc[i] == LV_GRID_FR(1));
            }
            CHECK(dsc[tracks] == LV_GRID_TEMPLATE_LAST);
        }
    }
}

TEST_CASE("GridLayout find_available takes the first free cell, scanning rows then columns",
          "[grid_layout][find]") {
    std::vector<GridPlacement> all_cells;
    for (int i = 0; i < 24; ++i) {
        all_cells.push_back({"fill_" + std::to_string(i), i % 6, i / 6, 1, 1});
    }
    const struct {
        const char* name;
        std::vector<GridPlacement> placed;
        int colspan;
        std::optional<std::pair<int, int>> at;
    } rows[] = {
        {"same row, after a widget", {{"w1", 0, 0, 2, 1}}, 2, {{2, 0}}},
        {"next row when the top is full", {{"a", 0, 0, 3, 1}, {"b", 3, 0, 3, 1}}, 1, {{0, 1}}},
        // Row 0 has no two adjacent free tracks.
        {"past a fragmented row",
         {{"c1", 0, 0, 1, 1}, {"c2", 2, 0, 1, 1}, {"c3", 4, 0, 1, 1}},
         2,
         {{0, 1}}},
        {"no space", all_cells, 1, std::nullopt},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
        for (const auto& p : row.placed) {
            REQUIRE(grid.place(p));
        }
        CHECK(grid.find_available(row.colspan, 1, kStep, kStep) == row.at);
    }
}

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

TEST_CASE("GridLayout dimensions: out-of-range breakpoints clamp to the array bounds",
          "[grid_layout][dimensions]") {
    // clamp_bp() is file-local in grid_layout.cpp; exercised here through
    // get_dimensions() with indices outside [Micro, XLarge].
    constexpr int kW = 710;
    constexpr int kH = 466;
    auto below = GridLayout::get_dimensions(static_cast<UiBreakpoint>(-1), kW, kH);
    auto micro = GridLayout::get_dimensions(UiBreakpoint::Micro, kW, kH);
    CHECK(below.cols == micro.cols);
    CHECK(below.rows == micro.rows);

    // The clamp lands on the LAST tier in GRID_CELL, which is XXLarge now that
    // the table carries a rung for it. A table one short lands on XLarge and
    // makes a 1080p panel draw a 720p-sized grid, so pinning XLarge here would
    // re-encode that.
    auto above = GridLayout::get_dimensions(
        static_cast<UiBreakpoint>(GridLayout::kNumBreakpoints + 3), kW, kH);
    auto top = GridLayout::get_dimensions(UiBreakpoint::XXLarge, kW, kH);
    CHECK(above.cols == top.cols);
    CHECK(above.rows == top.rows);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "PanelWidgetDef: a sub-cell floor belongs only to a widget that can decline one",
                 "[widget_def][half_cell][1126][1559]") {
    // fits_at measures in theme tokens (a dot of space_md), so the theme is loaded.
    // A one-track span is 31-40px on the small tiers, which clips a widget whose
    // layout is authored around whole cells. Only a widget that measures itself
    // may sit below a cell on either axis, because only it can refuse a box it
    // cannot draw: PanelWidget::fits_at is consulted by the resize clamp and the
    // load path alike, and grow_span_to_fit lifts the span back above the floor
    // when the answer is no. The rule is the same on both axes: a tile short
    // enough to lose its stack lays its glyph beside its text instead.
    constexpr int cell = GridLayout::TRACKS_PER_CELL;
    int sub_cell_cols = 0;
    int sub_cell_rows = 0;
    // The factories are filled in by registration, not by the static table.
    helix::init_widget_registrations();
    for (const auto& def : helix::get_all_widget_defs()) {
        INFO("widget " << def.id);
        const bool narrow = def.effective_min_colspan() < cell;
        const bool short_ = def.effective_min_rowspan() < cell;
        if (!narrow && !short_) {
            continue;
        }
        // Below a cell on an axis, so it must step by a half cell on that axis.
        if (narrow) {
            ++sub_cell_cols;
            CHECK(def.supports_half_col);
        }
        if (short_) {
            ++sub_cell_rows;
            CHECK(def.supports_half_row);
        }
        // ...and be able to refuse one.
        REQUIRE(def.factory != nullptr);
        auto instance = def.factory(def.id);
        REQUIRE(instance != nullptr);
        // fits_at must be a real predicate, not a constant: a widget allowed
        // below a whole cell has to accept a roomy box and refuse a box nothing
        // can be drawn in. The sizes it refuses in between are geometry- and
        // tier-dependent, which is what test_widget_content_fits measures at
        // the smallest span each widget is actually offered; pinning a specific
        // one here would pin this tier's arithmetic, not the rule.
        INFO("widget " << def.id << " sits below a whole cell, so fits_at must discriminate");
        CHECK(instance->fits_at(480, 480));
        CHECK_FALSE(instance->fits_at(1, 1));
    }

    // A registry where nothing sits below a cell would pass the loop above
    // having checked none of this.
    INFO("widgets authored below a whole cell wide");
    CHECK(sub_cell_cols > 0);
    INFO("widgets authored below a whole cell tall");
    CHECK(sub_cell_rows > 0);
}

// Auto-placement gives every widget its declared minimum first, so widget count is maximized, and
// only then grows anything back toward its authored default (#1216).

TEST_CASE("GridLayout find_available_bottom_min grants the minimum and says why it cannot",
          "[grid_layout][find][minfirst][1216]") {
    GridLayout grid(UiBreakpoint::Micro, kGrid6x4);
    // tips: authored 4x2, minimum 2x1. The grid could hold 4x2; minimum-first packs 2x1.
    auto fit = grid.find_available_bottom_min(2, 1, kStep, kStep);
    CHECK(fit.failure == GridLayout::PlacementFailure::None);
    CHECK(fit.colspan == 2);
    CHECK(fit.rowspan == 1);
    CHECK(fit.col == 4);
    CHECK(fit.row == 3);

    // 7 columns never fit 6, on an empty grid: not "grid full".
    fit = grid.find_available_bottom_min(7, 1, kStep, kStep);
    CHECK(fit.failure == GridLayout::PlacementFailure::TooLargeForGrid);
    CHECK_FALSE(fit.placed());

    for (int r = 0; r < 4; ++r) {
        REQUIRE(grid.place({"filler" + std::to_string(r), 0, r, 6, 1}));
    }
    fit = grid.find_available_bottom_min(1, 1, kStep, kStep);
    CHECK(fit.failure == GridLayout::PlacementFailure::GridFull);
    CHECK_FALSE(fit.placed());

    const std::string full = GridLayout::failure_text(GridLayout::PlacementFailure::GridFull);
    const std::string too_large =
        GridLayout::failure_text(GridLayout::PlacementFailure::TooLargeForGrid);
    CHECK(too_large != full);
    CHECK_FALSE(too_large.empty());
}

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

TEST_CASE_METHOD(XMLTestFixture, "GridLayout gutter_px: the theme's spacing widens the gap",
                 "[grid_layout][gutter][theme]") {
    // 800x480 is the medium class: home_grid_gap 5, space_xs 5.
    const struct {
        int spacing;
        int gutter;
    } rows[] = {{0, 5}, {1, 10}, {2, 15}, {7, 15}};
    ThemeData theme = active_theme();
    for (const auto& row : rows) {
        CAPTURE(row.spacing);
        theme.properties.widget_spacing = row.spacing;
        set_active_theme(theme);
        CHECK(GridLayout::gutter_px() == row.gutter);
    }
}
