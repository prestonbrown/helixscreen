// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_grid_edit_drop.cpp
 * @brief How a released home-grid edit drag resolves: move its widget, create
 * a page before the first or past the last one, swap it with the widget it
 * lands on, return to its origin page, or snap back
 * (prestonbrown/helixscreen#1638, prestonbrown/helixscreen#1503).
 */

#include "grid_edit_drop.h"
#include "grid_layout.h"
#include "panel_widget_registry.h"

#include "../catch_amalgamated.hpp"

using helix::GridLayout;

namespace {

/// A 12x8 track grid, and a one-cell widget of two tracks each way.
constexpr int kCols = 12;
constexpr int kRows = 8;

} // namespace

// --- placement_refusal: the check behind `ctl home place` -------------------

TEST_CASE("a placement is refused outside the def's spans, off whole cells, or on a taken track",
          "[grid_edit][ctl]") {
    helix::PanelWidgetDef def;
    def.id = "probe";
    def.colspan = 2;
    def.rowspan = 2;
    def.max_colspan = 8;
    def.max_rowspan = 4;
    GridLayout occupancy(UiBreakpoint::Medium, {kCols, kRows});
    REQUIRE(occupancy.place({"other", 8, 0, 2, 2}));

    CHECK(helix::placement_refusal(def, occupancy, 0, 0, 8, 4).empty());
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 10, 2).empty()); // past max
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 2, 6).empty());  // past max
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 3, 2).empty());  // half cell
    CHECK(helix::placement_refusal(def, occupancy, 6, 0, 4, 2) ==
          "2x1 at (3, 0) overlaps another widget");
    CHECK(helix::placement_refusal(def, occupancy, 10, 2, 4, 2) ==
          "2x1 at (5, 1) leaves the 6x4 grid");

    def.supports_half_col = true;
    CHECK(helix::placement_refusal(def, occupancy, 0, 0, 3, 2).empty());
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 2, 3).empty()); // rows stay whole
}
