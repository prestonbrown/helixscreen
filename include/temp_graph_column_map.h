// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lvgl/lvgl.h>

#include <cstdint>
#include <vector>

/**
 * @file temp_graph_column_map.h
 * @brief Where the gradient's fill starts, per pixel column.
 *
 * The gradient under a temperature trace is drawn column by column: each column
 * is filled from the curve down to the chart floor with the same vertical ramp,
 * so ONE number per column - the top row, series_y - fully determines the
 * pixels. Two things need that number and they must agree exactly:
 *
 *   - gradient_render_columns(), which draws it, and
 *   - the cache signature, which decides whether a redraw can be skipped.
 *
 * They were separate copies of the same integer math. That is a silent-staleness
 * hazard: change the renderer's mapping and the signature keeps answering for
 * the old one, so it reports "unchanged" for frames that now render differently
 * and the graph freezes. One definition, used by both.
 */

namespace helix::temp_graph {

/// A column the renderer does not fill (no data, or the curve at/below the
/// floor). Distinct from any real row so a signature can hash it as its own
/// value - a column appearing or disappearing must change the hash.
inline constexpr int32_t kColumnNotDrawn = INT32_MIN;

/// Fractional point index for pixel column @p x, in 8.8 fixed point.
/// Mirrors the renderer: columns (not segments) are walked so each pixel column
/// is produced exactly once, which is what stops overlapping semi-transparent
/// fills compounding into dark bands where segments meet.
inline void column_to_point(int32_t x, int32_t cw, int32_t pc, int32_t& idx, int32_t& frac) {
    const int32_t frac_256 = x * (pc - 1) * 256 / (cw - 1);
    idx = frac_256 / 256;
    frac = frac_256 & 255;
    if (idx >= pc - 1) {
        idx = pc - 2;
        frac = 255;
    }
}

/**
 * @brief Row of the curve for one column, content-relative, or kColumnNotDrawn
 * when neither bracketing value has data.
 *
 * @param v0,v1   Chart values bracketing the column (raw, may be
 *                LV_CHART_POINT_NONE)
 * @param frac    Interpolation weight between them, 0-255
 * @param y_min,y_max  Chart value range
 * @param ch      Content height in pixels; the floor sits at ch
 *
 * Clamped to the top (0); a value at or below the axis minimum lands on the
 * floor row, ch.
 */
inline int32_t column_curve_y(int32_t v0, int32_t v1, int32_t frac, int32_t y_min, int32_t y_max,
                              int32_t ch) {
    const int32_t floor_y = ch;
    if (v0 == LV_CHART_POINT_NONE && v1 == LV_CHART_POINT_NONE) {
        return kColumnNotDrawn;
    }
    if (v0 == LV_CHART_POINT_NONE) {
        v0 = v1;
    }
    if (v1 == LV_CHART_POINT_NONE) {
        v1 = v0;
    }

    const int32_t py0 = floor_y - lv_map(v0, y_min, y_max, 0, ch);
    const int32_t py1 = floor_y - lv_map(v1, y_min, y_max, 0, ch);
    const int32_t curve_y = py0 + (py1 - py0) * frac / 256;
    return curve_y < 0 ? 0 : curve_y;
}

/// Top row of the fill for one column (column_curve_y()), or kColumnNotDrawn:
/// no data, or the curve at or below the floor, where no column is left to fill.
inline int32_t column_series_y(int32_t v0, int32_t v1, int32_t frac, int32_t y_min, int32_t y_max,
                               int32_t ch) {
    const int32_t series_y = column_curve_y(v0, v1, frac, y_min, y_max, ch);
    if (series_y == kColumnNotDrawn || series_y >= ch) {
        return kColumnNotDrawn;
    }
    return series_y;
}

/// One vertex of a series' line, content-relative; y may fall between rows.
/// A vertex with brk set breaks the line there.
struct LinePoint {
    int32_t x;
    float y;
    bool brk = false;
};

/// How far, in px, a simplified series line may stray from a column's own row.
inline constexpr float kLineTolerance = 1.0f;

/**
 * @brief A series' line through the curve's row in every pixel column.
 *
 * The same column mapping the gradient fill uses (column_to_point(),
 * column_curve_y()), so the line runs along the fill's top edge. A
 * column with no data, or with a value over @p y_max, breaks the line there
 * rather than drawing a clamped bar along the top. Collinear runs collapse:
 * every segment passes within kLineTolerance of each column's row, and ends
 * only where it could not, so a held temperature draws one segment.
 * Rows are clamped to ch - 1 so a reading at the floor stays inside the plot.
 *
 * @param y_data  The series' chart values, a ring of @p pc starting at @p start
 */
std::vector<LinePoint> series_line_points(const int32_t* y_data, uint32_t start, int32_t pc,
                                          int32_t cw, int32_t ch, int32_t y_min, int32_t y_max);

/// The series line's width, px, for a plot @p plot_width x @p plot_height:
/// 2 on a small plot (a home tile, a 480x272 screen), growing with the shorter
/// side to 4.
int32_t series_stroke_width(int32_t plot_width, int32_t plot_height);

} // namespace helix::temp_graph
