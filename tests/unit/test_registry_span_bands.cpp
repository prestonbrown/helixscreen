// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_registry_span_bands.cpp
 * @brief Every authored registry span fits the narrowest grid and keeps to whole cells.
 */

#include "ui_breakpoint.h"

#include "grid_layout.h"
#include "panel_widget_registry.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("registry spans: no authored span exceeds the narrowest grid",
          "[widget_def][span_bands]") {
    // A widget wider or taller at its declared MINIMUM than the grid is
    // TooLargeForGrid and gets disabled at boot with a toast. 272x480 is the
    // narrowest column axis of any shipping panel.
    auto d = GridLayout::get_dimensions(UiBreakpoint::Micro, 264, 394);
    REQUIRE(d.cols == 8);
    REQUIRE(d.rows == 12);

    for (const auto& def : get_all_widget_defs()) {
        INFO("widget " << def.id << " min " << def.effective_min_colspan() << "x"
                       << def.effective_min_rowspan() << " on a " << d.cols << "x" << d.rows
                       << " grid");
        CHECK(def.effective_min_colspan() <= d.cols);
        CHECK(def.effective_min_rowspan() <= d.rows);
    }
}

TEST_CASE("registry spans: a whole-cell widget spans a whole number of cells",
          "[widget_def][span_bands]") {
    // Edit mode snaps a widget with no half-cell flag to a TRACKS_PER_CELL step
    // on that axis (GridEditMode::snap_step_for), and the lattice only draws a
    // drop target on those boundaries. An authored odd span would therefore be a
    // size the user can never restore after one drag.
    constexpr int cell = GridLayout::TRACKS_PER_CELL;
    for (const auto& def : get_all_widget_defs()) {
        INFO("widget " << def.id);
        if (!def.supports_half_col) {
            CHECK(def.colspan % cell == 0);
            CHECK(def.effective_min_colspan() % cell == 0);
            CHECK(def.effective_max_colspan() % cell == 0);
        }
        if (!def.supports_half_row) {
            CHECK(def.rowspan % cell == 0);
            CHECK(def.effective_min_rowspan() % cell == 0);
            CHECK(def.effective_max_rowspan() % cell == 0);
        }
    }
}
