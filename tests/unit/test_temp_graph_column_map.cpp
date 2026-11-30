// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_temp_graph_column_map.cpp
 * @brief The per-column mapping the gradient renderer and its cache both use.
 *
 * Run with: ./build/bin/helix-tests "[temp_graph][gradient]"
 *
 * column_series_y() decides two things at once, which is why it is worth
 * testing on its own:
 *
 *   - WHERE the gradient fill starts in a column (the renderer), and
 *   - WHETHER a redraw can be skipped (the cache signature hashes it).
 *
 * The second is the interesting one. A pushed sample always shifts the curve,
 * so the cache is dirtied every time; hashing raw sample values is exact and
 * useless, because real temperatures jitter a tenth of a degree per sample and
 * the hash then always changes. Measured on a Creality K2 Plus that produced 40
 * renders, 0 skips, median 167ms each. Quantising to the pixel row instead made
 * roughly half the frames skippable - so the "a sub-pixel change maps to the
 * same row" case below is the whole optimisation, and the "a real move does
 * NOT" case is what stops it freezing the graph.
 */

#include "temp_graph_column_map.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::temp_graph::column_series_y;
using helix::temp_graph::column_to_point;
using helix::temp_graph::kColumnNotDrawn;

namespace {
// Deci-degrees, matching the chart's storage: 0-250C over a 100px content box.
constexpr int32_t kYMin = 0;
constexpr int32_t kYMax = 2500;
constexpr int32_t CH = 100;

int32_t at(int32_t deci) {
    return column_series_y(deci, deci, 0, kYMin, kYMax, CH);
}
} // namespace

TEST_CASE("Column mapping places a value at the expected pixel row",
          "[temp_graph][gradient][column_map]") {
    // Top of range sits at the top row, bottom of range falls to the floor and
    // so is not drawn at all.
    CHECK(at(kYMax) == 0);
    CHECK(at(kYMin) == kColumnNotDrawn);

    // Mid-range lands mid-box. Derived from the range, not copied from the
    // implementation: half the span should be half the height above the floor.
    CHECK(at(kYMax / 2) == CH / 2);
}

TEST_CASE("A sub-pixel change within a row maps to the same row",
          "[temp_graph][gradient][column_map]") {
    // One pixel spans (kYMax - kYMin) / CH = 25 deci-degrees, i.e. 2.5 C, and
    // the per-sample jitter on a real printer is far smaller. Sit mid-bucket:
    // the contract is that jitter INSIDE a row is invisible, not that every
    // small change is - a value sitting on a boundary still flips, which is the
    // next test and is why the measured skip rate was ~47% rather than 100%.
    const int32_t one_px = (kYMax - kYMin) / CH; // 25
    const int32_t base = 1000 + one_px / 2;      // mid-row, not on the edge
    const int32_t row = at(base);
    REQUIRE(row != kColumnNotDrawn);

    CHECK(at(base + 1) == row); // +0.1 C
    CHECK(at(base + 5) == row); // +0.5 C
    CHECK(at(base - 5) == row); // -0.5 C

    // This is exactly the case the old value-hash could not see, and why it
    // never skipped a frame.
    CHECK(at(base + 1) == at(base - 1));
}

TEST_CASE("A change across a row boundary is still reported",
          "[temp_graph][gradient][column_map]") {
    // Quantising is not free: a value sitting on a boundary flips row for a
    // 0.1 C move, so those frames still render. That is correct - the skip must
    // never hide a change that reaches the screen - and it is why the optimisation
    // removes about half the renders rather than all of them.
    const int32_t one_px = (kYMax - kYMin) / CH;
    const int32_t on_edge = 1000; // exactly 40 * one_px
    REQUIRE(on_edge % one_px == 0);
    CHECK(at(on_edge + 1) != at(on_edge - 1));
}

TEST_CASE("A change big enough to move a row is reported", "[temp_graph][gradient][column_map]") {
    const int32_t base = 1000;
    const int32_t row = at(base);
    REQUIRE(row != kColumnNotDrawn);

    // A full pixel's worth must move, or the skip would freeze a graph that is
    // genuinely changing.
    const int32_t one_px = (kYMax - kYMin) / CH;
    CHECK(at(base + 2 * one_px) != row);
    CHECK(at(base - 2 * one_px) != row);
}

TEST_CASE("Missing points are reported as not drawn", "[temp_graph][gradient][column_map]") {
    SECTION("both ends missing") {
        CHECK(column_series_y(LV_CHART_POINT_NONE, LV_CHART_POINT_NONE, 128, kYMin, kYMax, CH) ==
              kColumnNotDrawn);
    }
    SECTION("one end missing falls back to the other, and still draws") {
        const int32_t solo = column_series_y(LV_CHART_POINT_NONE, 1000, 128, kYMin, kYMax, CH);
        CHECK(solo != kColumnNotDrawn);
        CHECK(solo == at(1000));
        CHECK(column_series_y(1000, LV_CHART_POINT_NONE, 128, kYMin, kYMax, CH) == solo);
    }
}

TEST_CASE("Interpolation honours the fractional weight", "[temp_graph][gradient][column_map]") {
    const int32_t lo = 500;
    const int32_t hi = 2000;

    // frac 0 is entirely the first point; 255 is (all but a step of) the second.
    CHECK(column_series_y(lo, hi, 0, kYMin, kYMax, CH) == at(lo));

    const int32_t mid = column_series_y(lo, hi, 128, kYMin, kYMax, CH);
    // Rows grow downward, so the midpoint sits between the two endpoint rows.
    CHECK(mid < at(lo));
    CHECK(mid > at(hi));
}

TEST_CASE("Column-to-point mapping spans the data and clamps at the end",
          "[temp_graph][gradient][column_map]") {
    constexpr int32_t CW = 200;
    constexpr int32_t PC = 50;

    int32_t idx = -1;
    int32_t frac = -1;

    column_to_point(0, CW, PC, idx, frac);
    CHECK(idx == 0);
    CHECK(frac == 0);

    // The last column must never index past the final pair, or the walk would
    // read off the end of the series.
    column_to_point(CW - 1, CW, PC, idx, frac);
    CHECK(idx == PC - 2);
    CHECK(frac == 255);

    // Monotonic across the sweep.
    int32_t prev = -1;
    for (int32_t x = 0; x < CW; ++x) {
        column_to_point(x, CW, PC, idx, frac);
        CHECK(idx >= prev);
        CHECK(idx <= PC - 2);
        CHECK(frac >= 0);
        CHECK(frac <= 255);
        prev = idx;
    }
}

// ============================================================================
// Series line (series_line_points, series_stroke_width)
//
// The series line is drawn from the same column mapping as the fill, through
// the curve's row in every pixel column, so it is one continuous line that sits
// on the fill's top edge. Collinear columns collapse into one segment.
// ============================================================================

namespace {

using helix::temp_graph::LinePoint;
using helix::temp_graph::series_line_points;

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
    const int32_t y = helix::temp_graph::column_curve_y(
        data[static_cast<size_t>(idx)], data[static_cast<size_t>(idx + 1)], frac, kYMin, kYMax, CH);
    return y == kColumnNotDrawn ? y : std::min(y, CH - 1);
}

} // namespace

TEST_CASE("Series line: a held temperature is one segment across the plot",
          "[temp_graph][column_map][series_line]") {
    const std::vector<int32_t> data(400, 2100);
    const auto line = series_line_points(data.data(), 0, 400, 330, CH, kYMin, kYMax);
    REQUIRE(line.size() == 2);
    CHECK(line.front().x == 0);
    CHECK(line.back().x == 329);
    CHECK(line.front().y == line.back().y);
    CHECK(line.front().y == at(2100));
}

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
    const auto line = series_line_points(data.data(), 0, 400, cw, CH, kYMin, kYMax);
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
    const auto line = series_line_points(data.data(), 0, 100, 100, CH, kYMin, kYMax);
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
    const auto line = series_line_points(data.data(), 10, 100, 100, CH, kYMin, kYMax);
    REQUIRE(line.size() >= 2);
    CHECK(line.front().y == at(500));
    CHECK(line.back().y == at(2000));
}

TEST_CASE("Series stroke grows with the plot, 2 to 4 px", "[temp_graph][column_map][series_line]") {
    using helix::temp_graph::series_stroke_width;
    CHECK(series_stroke_width(100, 70) == 2);  // a home tile
    CHECK(series_stroke_width(330, 140) == 2); // a 480x272 graph page
    CHECK(series_stroke_width(600, 300) == 3); // 800x480
    CHECK(series_stroke_width(800, 420) == 4); // 1024x600
    CHECK(series_stroke_width(4000, 4000) == 4);
    CHECK(series_stroke_width(0, 0) == 2);
}
