// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_catalog_fit.cpp
 * @brief The catalog says why a widget does not fit. Row state and placement share
 *        find_catalog_placement(), so a row never claims room placement would refuse.
 */

#include "ui_breakpoint.h"
#include "ui_nav_manager.h"
#include "ui_widget_catalog_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "config.h"
#include "grid_edit_mode.h"
#include "grid_layout.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "scope_exit.h"
#include "theme_manager.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A def sized only by the fields the placement search reads. The registry's
/// own defs are pinned by other suites; what varies here is the span pair.
PanelWidgetDef def_with_spans(int colspan, int rowspan, int min_colspan, int min_rowspan) {
    PanelWidgetDef def{};
    def.id = "fit_test_widget";
    def.display_name = "Fit Test";
    def.colspan = colspan;
    def.rowspan = rowspan;
    def.min_colspan = min_colspan;
    def.min_rowspan = min_rowspan;
    return def;
}

/// Whole-cell widget on a whole-cell step, the common case.
constexpr int CELL = GridLayout::TRACKS_PER_CELL;

} // namespace

// The placement search, driven directly

TEST_CASE("find_catalog_placement: origin first, then a free spot, shrinking to fit",
          "[widget_catalog][fit]") {
    struct Spot {
        int col, row, colspan, rowspan;
    };
    struct Row {
        const char* name;
        int blocked_cols; // columns 0..n-1 are taken over all eight rows
        int def_span, min_span;
        int origin_col, origin_row;
        std::optional<Spot> want;
    };
    const Row rows[] = {
        {"free origin", 0, 4, 4, 2, 2, Spot{2, 2, 4, 4}},
        {"taken origin", 4, 4, 4, 2, 2, Spot{4, 0, 4, 4}},
        // (1,1) is not a whole-cell boundary; the search must not place there.
        {"origin off the snap step", 0, 2, 2, 1, 1, Spot{0, 0, 2, 2}},
        {"shrinks into a two-track strip", 6, 4, 2, 2, 2, Spot{6, 0, 2, 4}},
        {"full grid", 8, 2, 2, 2, 2, std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        GridLayout grid(UiBreakpoint::Medium, {8, 8});
        if (row.blocked_cols > 0) {
            REQUIRE(grid.place({"blocker", 0, 0, row.blocked_cols, 8}));
        }
        const auto def = def_with_spans(row.def_span, row.def_span, row.min_span, row.min_span);

        const auto p =
            find_catalog_placement(grid, def, row.origin_col, row.origin_row, CELL, CELL);

        REQUIRE(p.has_value() == row.want.has_value());
        if (row.want) {
            CHECK(p->col == row.want->col);
            CHECK(p->row == row.want->row);
            CHECK(p->colspan == row.want->colspan);
            CHECK(p->rowspan == row.want->rowspan);
        }
    }
}
