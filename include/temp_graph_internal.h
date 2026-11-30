// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file temp_graph_internal.h
 * @brief Internals of the temperature graph shared between ui_temp_graph.cpp,
 *        temp_graph_tooltip.cpp, and the unit tests.
 *
 * NOT part of the widget's public API (that is ui_temp_graph.h). Anything here
 * is an implementation detail two translation units happen to need in common.
 */

#pragma once

#include "ui_temp_graph.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace helix::temp_graph_internal {

/// Geometry of the chart's content rect (inside padding) plus the deci-degree
/// Y range. Computed from the chart object directly (no draw context), so it is
/// valid from a draw callback, from an async recompute, and from a press handler.
struct temp_graph_geometry_t {
    int32_t cx1, cy1; ///< content top-left (absolute display coords)
    int32_t cw, ch;   ///< content width / height
    int32_t y_min, y_max;
    uint32_t point_count;
};

/// @return false when the chart is too small or the range is degenerate.
bool temp_graph_compute_geometry(ui_temp_graph_t* graph, temp_graph_geometry_t* g);

/// The time span the chart currently represents, plus the tick cadence shared
/// by the X-axis labels and the vertical grid lines.
struct temp_graph_time_axis_t {
    int64_t latest_ms;   ///< Time at the right edge
    int64_t leftmost_ms; ///< Time at the left edge
    int64_t total_ms;    ///< Full window width in ms
    int64_t interval_ms; ///< Spacing between labels / grid lines
    int64_t first_ms;    ///< First tick at or after the left edge
};

temp_graph_time_axis_t temp_graph_time_axis(const ui_temp_graph_t* graph);

/// The row the legend chips draw in (absolute display coords). Empty (x2 < x1)
/// when no legend draws: the feature is off, or one series needs no key.
lv_area_t temp_graph_legend_row(ui_temp_graph_t* graph);

/// The dash and gap, in px, of a 1px dashed target line.
struct TargetDash {
    int32_t dash;
    int32_t gap;
};

/// The target line's dashes for a plot @p plot_width x @p plot_height px: 6 on,
/// 4 off on a 300px plot, scaled with its shorter side so a small chart (a home
/// tile, a 480x272 screen) does not draw a few coarse blotches, and kept within
/// 2/2 (shorter reads as noise on a 1px line) and 10/7.
TargetDash target_dash_pattern(int32_t plot_width, int32_t plot_height);

/// Contiguous runs of non-zero target samples in target_deci_buf.
std::vector<std::pair<int, int>> segment_target_buf(const int16_t* buf, int count);

/// Runs of equal target value within [from, to).
std::vector<std::pair<int, int>> coalesce_target_runs(const int16_t* buf, int from, int to);

/**
 * Resolve a series `id` (the monotonically increasing handle returned by
 * ui_temp_graph_add_series, never reused) to its current slot in
 * graph->series_meta (the first free array position at add time, reused
 * after a remove). The two diverge after any remove-then-add, so callers
 * must never index series_meta by id directly.
 *
 * Declared here (not temp_graph_tooltip.h) so unit tests can exercise the
 * id/slot divergence case directly, per this header's own doc comment above.
 *
 * @return nullptr when no live slot carries that id.
 */
const ui_temp_series_meta_t* find_meta_by_id(const ui_temp_graph_t* graph, SeriesId id);
ui_temp_series_meta_t* find_meta_by_id(ui_temp_graph_t* graph, SeriesId id);

} // namespace helix::temp_graph_internal
