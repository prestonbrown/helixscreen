// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/ui_temp_graph_scaling.h"
#include "temp_graph_column_map.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::temp_graph::column_series_y;
using helix::temp_graph::column_to_point;
using helix::temp_graph::kColumnNotDrawn;
using helix::temp_graph::LinePoint;
using helix::temp_graph::series_line_points;

namespace {

// Deci-degrees, matching the chart's storage: 0-250C over a 100px content box.
constexpr int32_t kYMin = 0;

constexpr int32_t kYMax = 2500;

constexpr int32_t kCh = 100;

int32_t at(int32_t deci) {
    return column_series_y(deci, deci, 0, kYMin, kYMax, kCh);
}

/// The polyline's row at column @p x, interpolated along the segment that spans
/// it; kColumnNotDrawn when no segment does.
double line_row_at(const std::vector<LinePoint>& line, int32_t x) {
    for (size_t i = 0; i + 1 < line.size(); ++i) {
        const LinePoint a = line[i];
        const LinePoint b = line[i + 1];
        if (a.brk || b.brk)
            continue;
        if (x >= a.x && x <= b.x) {
            if (a.x == b.x)
                return a.y;
            return a.y + static_cast<double>(b.y - a.y) * (x - a.x) / (b.x - a.x);
        }
    }
    return kColumnNotDrawn;
}

/// The curve's row in column @p x as the fill computes it (top clamped, floor
/// kept inside the plot), the row the line must pass through.
int32_t curve_row(const std::vector<int32_t>& data, int32_t x, int32_t cw) {
    const int32_t pc = static_cast<int32_t>(data.size());
    int32_t idx = 0;
    int32_t frac = 0;
    column_to_point(x, cw, pc, idx, frac);
    const int32_t y = helix::temp_graph::column_curve_y(data[static_cast<size_t>(idx)],
                                                        data[static_cast<size_t>(idx + 1)], frac,
                                                        kYMin, kYMax, kCh);
    return y == kColumnNotDrawn ? y : std::min(y, kCh - 1);
}

} // namespace

// The per-column mapping the gradient renderer and its cache both use.
//
// column_series_y() decides two things at once, which is why it is worth
// testing on its own:
//
//   - WHERE the gradient fill starts in a column (the renderer), and
//   - WHETHER a redraw can be skipped (the cache signature hashes it).
//
// The second is the interesting one. A pushed sample always shifts the curve,
// so the cache is dirtied every time; hashing raw sample values is exact and
// useless, because real temperatures jitter a tenth of a degree per sample and
// the hash then always changes. Measured on a Creality K2 Plus that produced 40
// renders, 0 skips, median 167ms each. Quantising to the pixel row instead made
// roughly half the frames skippable - so the "a sub-pixel change maps to the
// same row" case below is the whole optimisation, and the "a real move does
// NOT" case is what stops it freezing the graph.

// Series line (series_line_points, series_stroke_width)
//
// The series line is drawn from the same column mapping as the fill, through
// the curve's row in every pixel column, so it is one continuous line that sits
// on the fill's top edge. Collinear columns collapse into one segment.

TEST_CASE("Series line: passes every column's row and never breaks on real data",
          "[temp_graph][column_map][series_line]") {
    // A ramp, a jittery hold and a cool-down: 400 samples over 330 columns,
    // more samples than columns as on a 480x272 screen.
    std::vector<int32_t> data;
    for (int i = 0; i < 100; ++i)
        data.push_back(250 + i * 19);
    for (int i = 0; i < 150; ++i)
        data.push_back(2150 + ((i * 7) % 5) * 4 - 8);
    for (int i = 0; i < 150; ++i)
        data.push_back(2150 - i * 12);
    const int32_t cw = 330;
    const auto line = series_line_points(data.data(), 0, 400, cw, kCh, kYMin, kYMax);
    REQUIRE(line.size() >= 2);
    for (const auto& p : line)
        REQUIRE_FALSE(p.brk);
    CHECK(line.front().x == 0);
    CHECK(line.back().x == cw - 1);
    // Vertices run left to right, so the line is one connected polyline.
    for (size_t i = 0; i + 1 < line.size(); ++i)
        CHECK(line[i].x < line[i + 1].x);
    // Every column sits within the tolerance of the line: it meets the fill's
    // top edge wherever the fill is drawn.
    for (int32_t x = 0; x < cw; ++x) {
        CAPTURE(x);
        CHECK(std::abs(line_row_at(line, x) - curve_row(data, x, cw)) <=
              helix::temp_graph::kLineTolerance + 1e-6);
    }
    // And it is far fewer segments than columns.
    CHECK(line.size() < static_cast<size_t>(cw) / 4);
}

TEST_CASE("Series line: a gap in the data or a value over the axis breaks the line",
          "[temp_graph][column_map][series_line]") {
    std::vector<int32_t> data(100, 1000);
    for (int i = 40; i < 50; ++i)
        data[static_cast<size_t>(i)] = LV_CHART_POINT_NONE;
    for (int i = 70; i < 80; ++i)
        data[static_cast<size_t>(i)] = kYMax + 500;
    const auto line = series_line_points(data.data(), 0, 100, 100, kCh, kYMin, kYMax);
    int breaks = 0;
    for (const auto& p : line)
        breaks += p.brk ? 1 : 0;
    CHECK(breaks == 2);
    // No vertex is clamped to the top row: an off-scale reading draws no bar.
    for (const auto& p : line)
        CHECK((p.brk || p.y > 0.5f));
}

TEST_CASE("Series line: the ring's start point is the left edge",
          "[temp_graph][column_map][series_line]") {
    // The chart's shift mode keeps the oldest sample at start, wrapping.
    std::vector<int32_t> data(100, 500);
    for (int i = 0; i < 10; ++i)
        data[static_cast<size_t>(i)] = 2000; // newest samples, stored at the front
    const auto line = series_line_points(data.data(), 10, 100, 100, kCh, kYMin, kYMax);
    REQUIRE(line.size() >= 2);
    CHECK(line.front().y == at(500));
    CHECK(line.back().y == at(2000));
}

TEST_CASE("Y-axis max grows past 80%, shrinks below 60%, and holds in between", "[scaling]") {
    constexpr TempGraphScaleParams defaults{};
    constexpr TempGraphScaleParams custom{.step = 50.0f,
                                          .floor = 100.0f,
                                          .ceiling = 400.0f,
                                          .expand_threshold = 0.90f,
                                          .shrink_threshold = 0.50f};
    struct Row {
        const char* name;
        float max;
        float temp;
        float buffer_max;
        float expected;
        TempGraphScaleParams params;
    };
    const Row rows[] = {
        {"at the expand threshold", 150.0f, 120.0f, 120.0f, 150.0f, defaults},
        {"just above it", 150.0f, 120.1f, 120.1f, 200.0f, defaults},
        {"the next step up", 250.0f, 205.0f, 205.0f, 300.0f, defaults},
        {"held at the ceiling", 300.0f, 500.0f, 500.0f, 300.0f, defaults},
        {"just above the shrink threshold", 200.0f, 121.0f, 121.0f, 200.0f, defaults},
        {"just below it", 200.0f, 119.9f, 119.9f, 150.0f, defaults},
        {"all the way down to the floor", 300.0f, 50.0f, 50.0f, 150.0f, defaults},
        {"below zero stays on the floor", 150.0f, -10.0f, -10.0f, 150.0f, defaults},
        {"a spike still on screen limits the shrink", 300.0f, 25.0f, 200.0f, 250.0f, defaults},
        {"a spike near the ceiling keeps it", 300.0f, 25.0f, 280.0f, 300.0f, defaults},
        {"custom: below 90%", 200.0f, 175.0f, 175.0f, 200.0f, custom},
        {"custom: above 90%", 200.0f, 185.0f, 185.0f, 250.0f, custom},
        {"custom: above 50%", 200.0f, 105.0f, 105.0f, 200.0f, custom},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(calculate_temp_graph_y_max(row.max, row.temp, row.buffer_max, row.params) ==
              row.expected);
    }
}
