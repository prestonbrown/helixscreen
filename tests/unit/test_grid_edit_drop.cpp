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

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::DropInput;
using helix::DropOutcome;
using helix::DropResolution;
using helix::GridLayout;
using helix::GridPlacement;
using helix::resolve_drop;

namespace {

/// A 12x8 track grid, and a one-cell widget of two tracks each way.
constexpr int kCols = 12;
constexpr int kRows = 8;
constexpr int SPAN = 2;
/// Two config pages: page 1 is the last, page 2 the next-page slot.
constexpr int kPages = 2;

/// A release on page @p page, previewing (@p col, @p row), of a drag whose entry
/// sits at (0,0) on page 0, with a next-page slot and the widget inside the
/// page frame.
DropInput on(int page, int col, int row) {
    DropInput in;
    in.page_index = page;
    in.page_count = kPages;
    in.origin_page = 0;
    in.origin_col = 0;
    in.origin_row = 0;
    in.colspan = SPAN;
    in.rowspan = SPAN;
    in.target_col = col;
    in.target_row = row;
    in.has_next_page_slot = true;
    in.past_right_border = false;
    return in;
}

DropInput past_right(DropInput in) {
    in.past_right_border = true;
    return in;
}

DropInput past_left(DropInput in) {
    in.past_left_border = true;
    return in;
}

DropInput no_slot(DropInput in) {
    in.has_next_page_slot = false;
    return in;
}

DropInput too_wide(DropInput in) {
    in.colspan = kCols + SPAN;
    return in;
}

DropInput only_page(DropInput in) {
    in.page_count = 1;
    return in;
}

DropInput from_row(DropInput in, int row) {
    in.origin_row = row;
    return in;
}

/// What a release resolves to. col and row are read for Move and CreatePage.
struct Want {
    DropOutcome outcome;
    int col = -1;
    int row = -1;
    bool prepend = false;
};

const Want kCancel{DropOutcome::Cancel};
const Want kReturn{DropOutcome::ReturnToOrigin};

Want moves(int col, int row) {
    return {DropOutcome::Move, col, row};
}
Want creates(int col, int row) {
    return {DropOutcome::CreatePage, col, row};
}
Want creates_before(int col, int row) {
    return {DropOutcome::CreatePage, col, row, true};
}

GridLayout occupied_by(const std::vector<GridPlacement>& widgets) {
    GridLayout grid(UiBreakpoint::Medium, {kCols, kRows});
    for (const GridPlacement& widget : widgets) {
        REQUIRE(grid.place(widget));
    }
    return grid;
}

} // namespace

TEST_CASE("a release moves its widget, creates a page, snaps back or returns home",
          "[1638][grid_edit][cross_page]") {
    const GridPlacement fan{"fan", 4, 0, SPAN, SPAN};
    // Full where a created page's entry lands: a created page is empty, so the
    // last page's widgets never decide it.
    const GridPlacement rightmost{"clock", kCols - SPAN, 4, SPAN, SPAN};
    const int last = kPages - 1; // kPages is the next-page slot
    const struct {
        const char* what;
        DropInput in;
        std::vector<GridPlacement> occupants;
        Want want;
    } rows[] = {
        {"a free cell on the origin page", on(0, 6, 2), {fan}, moves(6, 2)},
        {"the origin cell", on(0, 0, 0), {fan}, kCancel},
        {"a cell the span overhangs the grid from", on(0, kCols - 1, 0), {fan}, kCancel},
        {"no previewed cell, origin page", on(0, -1, -1), {fan}, kCancel},
        {"the origin's coordinates on another page", on(1, 0, 0), {fan}, moves(0, 0)},
        {"a held cell on another page", on(1, 4, 0), {fan}, kReturn},
        {"no previewed cell, another page", on(1, -1, -1), {fan}, kReturn},
        {"a cell on the next-page slot", on(kPages, 6, 2), {}, creates(6, 2)},
        {"the slot with no previewed cell", on(kPages, -1, -1), {}, kReturn},
        {"the slot with no page to create", no_slot(on(kPages, 6, 2)), {}, kReturn},
        {"the slot, a cell an empty page cannot hold", on(kPages, kCols - 1, 0), {}, kReturn},
        {"past the last page's right",
         past_right(on(last, 8, 4)),
         {rightmost},
         creates(kCols - SPAN, 4)},
        {"past right, no previewed row",
         past_right(on(last, -1, -1)),
         {},
         creates(kCols - SPAN, 0)},
        {"past right, too wide for a page", too_wide(past_right(on(last, 0, 0))), {}, kReturn},
        {"past right of the only page",
         only_page(past_right(on(0, 6, 2))),
         {},
         creates(kCols - SPAN, 2)},
        {"inside the last page, after a flip back", on(last, 6, 2), {}, moves(6, 2)},
        {"past an earlier page's right", past_right(on(0, 6, 2)), {}, moves(6, 2)},
        {"past right with no page to create", no_slot(past_right(on(last, 6, 2))), {}, moves(6, 2)},
        // A page created before page 0 lands the entry in the leftmost columns.
        {"past the first page's left", past_left(on(0, 6, 2)), {fan}, creates_before(0, 2)},
        {"past left, no previewed row", past_left(on(0, -1, -1)), {}, creates_before(0, 0)},
        {"past left, too wide for a page", too_wide(past_left(on(0, 0, 0))), {}, kCancel},
        {"past left with no page to create", no_slot(past_left(on(0, 6, 2))), {fan}, moves(6, 2)},
        {"past a later page's left", past_left(on(1, 6, 2)), {}, moves(6, 2)},
    };
    for (const auto& row : rows) {
        INFO(row.what);
        const DropResolution drop = resolve_drop(row.in, occupied_by(row.occupants));
        CHECK(drop.outcome == row.want.outcome);
        CHECK(drop.prepend_page == row.want.prepend);
        if (row.want.col >= 0) {
            CHECK(drop.col == row.want.col);
            CHECK(drop.row == row.want.row);
        }
    }
}

TEST_CASE("a release onto one other widget on the origin page swaps the two, when both fit",
          "[1503][grid_edit]") {
    // The dragged entry sits at (0,0), SPAN x SPAN; the occupant takes its origin cell.
    const GridPlacement fan{"fan", 4, 0, SPAN, SPAN};
    const GridPlacement lamp{"lamp", 2, 0, SPAN, SPAN};
    const GridPlacement wide{"wide", 4, 0, 2 * SPAN, SPAN};
    const GridPlacement near_wide{"wide", 2, 0, 2 * SPAN, SPAN};
    const GridPlacement tall{"tall", 4, 0, SPAN, 2 * SPAN};
    const struct {
        const char* what;
        DropInput in;
        std::vector<GridPlacement> occupants;
        GridPlacement swapped; ///< Empty id: nothing commits
    } rows[] = {
        {"a same-span widget, on its cell", on(0, 4, 0), {fan}, {"fan", 0, 0, SPAN, SPAN}},
        {"one the preview only overlaps", on(0, 3, 1), {fan}, {"fan", 0, 0, SPAN, SPAN}},
        {"a wider widget with room", on(0, 4, 0), {wide}, {"wide", 0, 0, 2 * SPAN, SPAN}},
        {"a taller widget with room",
         from_row(on(0, 4, 0), 2),
         {tall},
         {"tall", 0, 2, SPAN, 2 * SPAN}},
        {"a landing that overlaps the dragged one's", on(0, 2, 0), {near_wide}, {}},
        {"a landing that overlaps a third widget", on(0, 4, 0), {wide, lamp}, {}},
        {"a landing that overhangs the grid", from_row(on(0, 4, 0), kRows - SPAN), {tall}, {}},
        {"a preview over two widgets", on(0, 3, 0), {fan, lamp}, {}},
    };
    for (const auto& row : rows) {
        INFO(row.what);
        const DropResolution drop = resolve_drop(row.in, occupied_by(row.occupants));
        if (row.swapped.widget_id.empty()) {
            CHECK(drop.outcome == DropOutcome::Cancel);
            continue;
        }
        REQUIRE(drop.outcome == DropOutcome::Swap);
        CHECK(drop.col == 4);
        CHECK(drop.row == 0);
        CHECK(drop.swapped.widget_id == row.swapped.widget_id);
        CHECK(drop.swapped.col == row.swapped.col);
        CHECK(drop.swapped.row == row.swapped.row);
        CHECK(drop.swapped.colspan == row.swapped.colspan);
        CHECK(drop.swapped.rowspan == row.swapped.rowspan);
    }
}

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
