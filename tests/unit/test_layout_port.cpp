// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_layout_port.cpp
 * @brief Porting a pre-v22 saved home layout onto the square-cell track grid.
 *
 * The migration that preceded this unplaced every hand-arranged widget, on the
 * grounds that config load knows no screen size. It does not, but the first
 * grid build does, so the port is deferred rather than impossible. These tests
 * pin the three properties that make a deferred port worth having over a reset:
 * a proportional grid reproduces the layout exactly, widgets that were flush
 * stay flush, and a widget the port cannot seat costs only itself its position.
 */

#include "../test_helpers/scoped_whole_cell_def.h"
#include "grid_layout.h"
#include "layout_port.h"
#include "panel_widget_registry.h"

#include <algorithm>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// By value: a reference return here trips -Wdangling-reference, which the
/// build takes as an error.
PortedPlacement by_id(const std::vector<PortedPlacement>& v, const std::string& id) {
    auto it =
        std::find_if(v.begin(), v.end(), [&](const PortedPlacement& p) { return p.id == id; });
    REQUIRE(it != v.end());
    return *it;
}

/// Do any two seated placements share a track?
bool any_overlap(const std::vector<PortedPlacement>& v) {
    for (size_t i = 0; i < v.size(); ++i) {
        if (!v[i].seated)
            continue;
        for (size_t j = i + 1; j < v.size(); ++j) {
            if (!v[j].seated)
                continue;
            const bool x = v[i].col < v[j].col + v[j].colspan && v[j].col < v[i].col + v[i].colspan;
            const bool y = v[i].row < v[j].row + v[j].rowspan && v[j].row < v[i].row + v[i].rowspan;
            if (x && y)
                return true;
        }
    }
    return false;
}

} // namespace

// legacy_grid_cols — the frozen pre-v22 column table

TEST_CASE("legacy_grid_cols: portrait divides width by the 160px target", "[layout_port][grid]") {
    // clamp(width / TARGET_CELL_W_PX, MIN_PORTRAIT_COLS=2, 16)
    CHECK(legacy_grid_cols(480, 800) == 3);
    CHECK(legacy_grid_cols(272, 480) == 2); // 272/160 = 1, floored up to the portrait minimum
    CHECK(legacy_grid_cols(320, 1480) == 2);
}

// legacy_grid_rows — recovered from the layout, not from a table

TEST_CASE("legacy_grid_rows: the tallest placed, enabled widget or the cached count",
          "[layout_port][grid]") {
    struct Row {
        const char* name;
        std::vector<LegacyPlacement> saved;
        int cached;
        int want;
    };
    const Row rows[] = {
        {"tallest placement",
         {{"printer_image", 0, 0, 2, 2}, {"print_status", 0, 2, 2, 2}, {"temperature", 2, 1, 1, 1}},
         0,
         4},
        // A hardware-gated widget had grown the grid; a stale cache does not shrink it.
        {"cache above the placements", {{"printer_image", 0, 0, 2, 2}}, 5, 5},
        {"cache below the placements", {{"printer_image", 0, 0, 2, 2}}, 1, 2},
        {"unpositioned entries",
         {{"printer_image", 0, 0, 2, 2}, {"temperature", -1, -1, 1, 1}},
         0,
         2},
        {"a disabled widget's stale row",
         {{"printer_image", 0, 0, 2, 2, true},
          {"print_status", 0, 2, 2, 2, true},
          {"temp_stack", 2, 5, 1, 1, false}},
         0,
         4},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(legacy_grid_rows(row.saved, row.cached) == row.want);
    }
}

// port_legacy_layout

TEST_CASE("port_legacy_layout: a half-cell widget may land on an odd track",
          "[layout_port][grid]") {
    // printer_image supports half cells on both axes. Spanning 1 of 3 old
    // columns onto a 9-track grid is exactly 3 tracks, which a whole-cell
    // widget could not hold.
    std::vector<LegacyPlacement> saved = {{"printer_image", 1, 0, 1, 1}};
    auto out = port_legacy_layout(saved, 3, 1, 9, 2);

    const auto& p = by_id(out, "printer_image");
    REQUIRE(p.seated);
    CHECK(p.colspan == 3);
    CHECK(p.col == 3);
}

TEST_CASE("port_legacy_layout: a collision costs only the colliding widget",
          "[layout_port][grid]") {
    // Two widgets stacked in a 1x2 old grid, ported onto a grid one cell tall.
    // The second cannot be seated; the first must keep its position, and the
    // loser must come back unseated rather than overlapping or vanishing.
    // The loser must be a whole-cell widget: one that snaps by a single track
    // could seat in the remainder and there would be no collision to observe.
    ScopedWholeCellDef whole_cell("width_sensor");
    const auto* loser = find_widget_def("width_sensor");
    REQUIRE(loser != nullptr);
    REQUIRE_FALSE(loser->supports_half_col);
    REQUIRE_FALSE(loser->supports_half_row);

    std::vector<LegacyPlacement> saved = {
        {"printer_image", 0, 0, 1, 1},
        {"width_sensor", 0, 1, 1, 1},
    };
    auto out = port_legacy_layout(saved, 1, 2, 2, 2);

    REQUIRE(out.size() == 2);
    CHECK(by_id(out, "printer_image").seated);
    CHECK_FALSE(by_id(out, "width_sensor").seated);
    CHECK(by_id(out, "width_sensor").col == -1);
    CHECK_FALSE(any_overlap(out));
}

TEST_CASE(
    "port_legacy_layout: a widget that cannot grow into a sliver gives back the rest of a cell",
    "[layout_port][grid]") {
    // The picture's edge lands at track 3 and fan_stack's at track 4. With the
    // picture held to three tracks it cannot close the one-track strip, so it
    // gives a track back and the strip becomes a whole cell.
    auto* picture = const_cast<PanelWidgetDef*>(find_widget_def("printer_image"));
    REQUIRE(picture != nullptr);
    const PanelWidgetDef saved_def = *picture;
    picture->max_colspan = 3;
    REQUIRE(picture->effective_min_colspan() <= 2);

    std::vector<LegacyPlacement> saved = {
        {"printer_image", 0, 0, 4, 2},
        {"fan_stack", 6, 0, 10, 2},
    };
    auto out = port_legacy_layout(saved, 16, 2, 10, 2);
    *picture = saved_def;

    const auto p = by_id(out, "printer_image");
    const auto f = by_id(out, "fan_stack");
    REQUIRE(p.seated);
    REQUIRE(f.seated);
    CHECK(p.colspan == 2);
    CHECK(f.col - (p.col + p.colspan) == GridLayout::TRACKS_PER_CELL);
}
