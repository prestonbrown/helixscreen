// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_stacked_row_layout.cpp
 * @brief The temp_stack tall-layout decision, exercised without a display.
 *
 * wants_icon_above() is the whole rule for the icon-over-temperature
 * layout: an authored height of more than one grid cell AND enough measured
 * pixels for every visible heater to draw two lines. The rowspan gate alone
 * would promote a 3-track widget on a Micro panel that has nowhere to put the
 * second line, and the pixel test alone would promote a one-cell widget on
 * XXLarge, where a single cell is tall enough to fit three stacked pairs.
 *
 * The widget-level counterpart (fonts and flex_flow actually applied to the
 * rows) is tests/unit/test_widget_size_temp_stack.cpp.
 */

#include "src/ui/panel_widgets/stacked_row_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
// A representative Small-tier row: 24px icon glyph, 12px temperature text,
// 2px between them.
constexpr StackedRowMetrics kSmallRow{24, 12, 2};
constexpr int kRowGap = 4;

// Height that exactly fits `rows` stacked heaters at kSmallRow.
constexpr int exact_fit(int rows) {
    return rows * (kSmallRow.icon_px + kSmallRow.icon_gap_px + kSmallRow.text_px) +
           (rows - 1) * kRowGap;
}
} // namespace

TEST_CASE("temp_stack stacks icon over value only with the authored height and the pixels",
          "[widget_size][temp_stack][layout]") {
    const int roomy = exact_fit(3) * 4;
    struct Row {
        const char* what;
        int rowspan, height, heaters;
        StackedRowMetrics metrics;
        bool stacks;
    };
    const Row rows[] = {
        // One grid cell keeps rows side by side however many pixels it is worth.
        {"one cell", 2, roomy, 3, kSmallRow, false},
        {"half a cell", 1, roomy, 3, kSmallRow, false},
        {"1.5 cells", 3, roomy, 3, kSmallRow, true},
        {"two cells", 4, roomy, 3, kSmallRow, true},
        {"exactly enough pixels", 4, exact_fit(3), 3, kSmallRow, true},
        {"one pixel short", 4, exact_fit(3) - 1, 3, kSmallRow, false},
        // No chamber sensor hides that row: two fit where three did not.
        {"three in two rows' height", 3, exact_fit(2), 3, kSmallRow, false},
        {"two in two rows' height", 3, exact_fit(2), 2, kSmallRow, true},
        {"never sized", 4, 0, 3, kSmallRow, false},
        {"negative height", 4, -1, 3, kSmallRow, false},
        {"every heater hidden", 4, roomy, 0, kSmallRow, false},
        // A zero line height would make any height look roomy enough.
        {"no icon font yet", 4, roomy, 3, {0, 12, 2}, false},
        {"no text font yet", 4, roomy, 3, {24, 0, 2}, false},
    };
    for (const Row& r : rows) {
        INFO(r.what);
        CHECK(wants_icon_above(r.rowspan, r.height, r.heaters, r.metrics, kRowGap) == r.stacks);
    }
}

namespace {
// Small-tier row with a 10px caption under the value, and columns 40px wide
// bare / 60px with the caption.
constexpr StackedRowMetrics kCaptionRow{24, 12, 2, 10};
constexpr ColumnWidths kCols{40, 60, 100};
constexpr int kColGap = 4;
constexpr int kBareHeight = 24 + 2 + 12;
constexpr int kCaptionHeight = kBareHeight + 2 + 10;
constexpr int widthFor(int rows, int column_px) {
    return rows * column_px + (rows - 1) * kColGap;
}
} // namespace

TEST_CASE("stack layout picks columns, big rows or the icon stack from the box",
          "[widget_size][stack_layout][layout]") {
    using Shape = StackShape;
    const int w = widthFor(3, kCols.captioned_px);
    const int tall = exact_fit(3) * 4;
    const int rows_h = 3 * 24 + 2 * kColGap; // the icon is the taller of icon and text
    REQUIRE(w >= kCols.min_box_px);
    REQUIRE(tall >= rows_h);
    REQUIRE(wants_icon_above(4, tall, 3, kCaptionRow, kColGap));
    // Per-row width: 24px icon, then a 40px value, then a 50px caption, 4px apart.
    const ColumnWidths beside{40, 60, 100, 24 + 4 + 40, 24 + 4 + 40 + 4 + 50};
    ColumnWidths margin = beside;
    margin.margin_px = 7;
    const int margin_w = widthFor(3, margin.captioned_px);
    const int margin_h = kCaptionHeight + 14;

    struct Row {
        const char* what;
        int colspan, rowspan, width, height, heaters;
        ColumnWidths cols;
        Shape shape;
        bool is;      // false: any shape but that one
        int captions; // -1: not checked
    };
    const Row rows[] = {
        {"one cell wide, any pixels", 2, 2, w * 4, 400, 3, kCols, Shape::Columns, false, -1},
        {"1.5 cells wide", kColumnsMinColspan, 2, w, 400, 3, kCols, Shape::Columns, true, -1},
        {"two cells wide", 4, 2, w, 400, 3, kCols, Shape::Columns, true, -1},
        {"caption fits", 4, 2, w, kCaptionHeight, 3, kCols, Shape::Columns, true, 1},
        {"caption one px too tall", 4, 2, w, kCaptionHeight - 1, 3, kCols, Shape::Columns, true, 0},
        {"caption one px too wide", 4, 2, w - 1, kCaptionHeight, 3, kCols, Shape::Columns, true, 0},
        {"too narrow for bare columns", 4, 2, widthFor(3, kCols.plain_px) - 1, 400, 3, kCols,
         Shape::Columns, false, -1},
        {"too short for icon and value", 4, 2, w, kBareHeight - 1, 3, kCols, Shape::Columns, false,
         -1},
        // The physical width band counts as well as the span.
        {"under the width band", 4, 2, kCols.min_box_px - 1, 400, 2, kCols, Shape::Columns, false,
         -1},
        {"at the width band", 4, 2, kCols.min_box_px, 400, 2, kCols, Shape::Columns, true, -1},
        {"square and tall", 4, 4, w, w, 3, kCols, Shape::IconAbove, true, -1},
        {"3:2 where stacking also fits", 4, 4, w, w * 2 / 3, 3, kCols, Shape::Columns, true, -1},
        {"unmeasured width", 4, 2, 0, 400, 3, kCols, Shape::Columns, false, -1},
        {"a single heater", 4, 2, w, 400, 1, kCols, Shape::Columns, false, -1},
        {"no column widths", 4, 2, w, 400, 3, {}, Shape::Columns, false, -1},
        {"square box, big rows", 4, 4, 200, 200, 3, beside, Shape::Rows, true, 1},
        {"the caption goes before the rows", 4, 4, beside.beside_captioned_px - 1, 200, 3, beside,
         Shape::Rows, true, 0},
        {"narrower than a row", 4, 4, beside.beside_plain_px - 1, 200, 3, beside, Shape::IconAbove,
         true, -1},
        {"one cell wide and tall", 2, 4, 300, 200, 3, beside, Shape::IconAbove, true, -1},
        {"one cell tall", 4, 2, 300, 200, 3, beside, Shape::Rows, false, -1},
        {"no beside width measured", 4, 4, 200, 200, 3, kCols, Shape::Rows, false, -1},
        // A margin each side of the rows, and of a column.
        {"rows and margins fit", 4, 4, 120, rows_h + 14, 3, margin, Shape::Rows, true, -1},
        {"a px short of the margins", 4, 4, 120, rows_h + 13, 3, margin, Shape::Rows, false, -1},
        {"column and margins fit", 4, 2, margin_w, margin_h, 3, margin, Shape::Columns, true, 1},
        {"a px short for the caption", 4, 2, margin_w, margin_h - 1, 3, margin, Shape::Columns,
         true, 0},
    };
    for (const Row& r : rows) {
        INFO(r.what);
        const auto got = classify_stack_layout(r.colspan, r.rowspan, r.width, r.height, r.heaters,
                                               kCaptionRow, kColGap, r.cols);
        CHECK((got.shape == r.shape) == r.is);
        if (r.captions >= 0)
            CHECK(got.captions == (r.captions == 1));
    }
}
