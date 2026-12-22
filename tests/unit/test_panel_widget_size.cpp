// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The size bands against cell extents measured per tier. Every predicate compares with >=, so a
// band one pixel low admits a single cell as two.

#include "ui_breakpoint.h"

#include "display_metrics.h"
#include "panel_widget_size.h"

#include "catch_amalgamated.hpp"

using namespace helix::widget_size;

namespace {

/// Restores the process-wide UI scale on the way out. The scale is global
/// state read by every band, so a test that raises it must put it back or the
/// rest of the suite measures against a scaled ladder.
struct ScopedUiScale {
    explicit ScopedUiScale(double scale) {
        helix::DisplayMetrics::set_active_scale(scale);
    }
    ~ScopedUiScale() {
        helix::DisplayMetrics::set_active_scale(1.0);
    }
};

} // namespace

TEST_CASE("w_normal and h_tall admit two cells and exclude one on every tier",
          "[widget_size][panel_widget_size]") {
    struct Row {
        const char* name;
        UiBreakpoint bp;
        int column_px; // one column, truncated as grid_track_extent() truncates it
        int row_px;    // one row
    };
    const Row rows[] = {
        {"micro", UiBreakpoint::Micro, 70, 64},   {"tiny", UiBreakpoint::Tiny, 68, 76},
        {"small", UiBreakpoint::Small, 65, 94},   {"medium", UiBreakpoint::Medium, 114, 112},
        {"large", UiBreakpoint::Large, 107, 141}, {"xlarge", UiBreakpoint::XLarge, 134, 169},
    };
    for (const auto& r : rows) {
        INFO(r.name << " " << r.column_px << "x" << r.row_px);
        CHECK(r.column_px < w_normal(r.bp));
        CHECK(r.row_px < h_tall(r.bp));
    }
    // The tightest real two-cell extents: two columns on Small, two rows on Micro.
    CHECK(135 >= w_normal(UiBreakpoint::Small));
    CHECK(131 >= h_tall(UiBreakpoint::Micro));
    // Micro portrait's one column is four tracks wide against a 12px type ladder, so it
    // rightly reads as normal. (Portrait 480x800 likewise overtakes span on physical size.)
    CHECK(131 >= w_normal(UiBreakpoint::Micro));
}

TEST_CASE("size bands scale with the high-DPI UI scale factor",
          "[widget_size][panel_widget_size]") {
    // A band asks "is there room for the roomy layout", and the UI scale grows
    // both sides of that question at once: GridLayout::get_dimensions() scales
    // the authored track edge, so a widget's cell gets wider, and
    // theme_manager scales the type ladder, so the text that has to fit gets
    // taller. A band that stayed on its authored pixels would answer the
    // question about a panel that no longer exists.
    //
    // Both sides go through DisplayMetrics::scaled_px(), so the cell-to-band
    // ratio is preserved and an authored span lands in the same band at every
    // scale — the same invariant the font_body ladder gives across tiers.
    const double scale = 1.578; // 405 DPI, the 1080x2400 phone case

    const int unscaled_w_normal = w_normal(UiBreakpoint::XXLarge);
    const int unscaled_w_wide = w_wide(UiBreakpoint::XXLarge);
    const int unscaled_h_tall = h_tall(UiBreakpoint::XXLarge);
    const int unscaled_h_taller = h_taller(UiBreakpoint::XXLarge);

    ScopedUiScale scaled(scale);

    CHECK(w_normal(UiBreakpoint::XXLarge) ==
          helix::DisplayMetrics::scaled_px(unscaled_w_normal, scale));
    CHECK(w_wide(UiBreakpoint::XXLarge) ==
          helix::DisplayMetrics::scaled_px(unscaled_w_wide, scale));
    CHECK(h_tall(UiBreakpoint::XXLarge) ==
          helix::DisplayMetrics::scaled_px(unscaled_h_tall, scale));
    CHECK(h_taller(UiBreakpoint::XXLarge) ==
          helix::DisplayMetrics::scaled_px(unscaled_h_taller, scale));

    // The regression this pins. On 1080x2400 the home grid quantises to 6
    // columns at this scale instead of 12, so the 2-cell fan stack is handed
    // 337px where the unscaled panel handed it 168px. Against an unscaled
    // 309px band that 337 read as "room for resolved fan names", and
    // FanStackWidget drew "Part Cooling Fan" into a cell 74px too narrow,
    // pushing the speed labels past the right screen edge.
    CHECK(168 < unscaled_w_normal);
    CHECK(337 < w_normal(UiBreakpoint::XXLarge));
}
