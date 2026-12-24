// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_buffer_slider_geometry.cpp
 * @brief Where the buffer slider's block, target window and end stops land,
 *        and how its trace is laid out. Pure, no LVGL.
 */

#include "buffer_slider_geometry.h"

#include <cmath>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

// 24 x 114: the strand overhangs 7 px at each end, the block travels a band
// from y = 9 to 105, 16 px tall with 80 px of travel, centre y = 17 + (1 - bias) * 40.
constexpr int kW = 24;
constexpr int kH = 114;

TEST_CASE("buffer slider: expanded above, compressed below, clamped to the housing",
          "[buffer][slider][geometry]") {
    CHECK(buffer_slider_geometry(0.0f, kW, kH).block.y == 49);
    CHECK(buffer_slider_geometry(0.0f, kW, kH).block.h == 16);
    CHECK(buffer_slider_y(0.0f, kH) == 57);
    CHECK(buffer_slider_geometry(-1.0f, kW, kH).block.y == 9);
    CHECK(buffer_slider_geometry(1.0f, kW, kH).block.y == 89);
    CHECK(buffer_slider_geometry(-3.0f, kW, kH).block.y == 9);
    CHECK(buffer_slider_geometry(3.0f, kW, kH).block.y == 89);
    CHECK(buffer_slider_geometry(std::nanf(""), kW, kH).block.y == 49);

    // The trace uses the full height the same way up.
    CHECK(buffer_trace_y(-1.0f, 101) == 0);
    CHECK(buffer_trace_y(0.0f, 101) == 50);
    CHECK(buffer_trace_y(1.0f, 101) == 100);
    CHECK(buffer_trace_y(3.0f, 101) == 100);
    CHECK(buffer_trace_y(0.5f, 0) == 0);

    // +1 bias is compressed, tension is expanded.
    CHECK(buffer_display_position(1.0f) == -1.0f);
    CHECK(buffer_display_position(-0.4f) == 0.4f);
    CHECK(buffer_display_position(0.0f) == 0.0f);
}

TEST_CASE("buffer_trace_polylines: newest at x = 0, each reading a step with its own band",
          "[buffer][trace][geometry][fill]") {
    // now = 100 s, 120 px wide: 60 s of history is 120 px, 2 px per second. Oldest to
    // newest: at the end stop, off center, near center.
    const std::vector<BufferTracePoint> w = {
        {10000, -0.95f, true}, {40000, 0.5f, true}, {70000, 0.1f, true}};
    const auto lines = buffer_trace_polylines(w, 100000, 120, 100);
    REQUIRE(lines.size() == 1);
    const auto& l = lines[0];
    REQUIRE(l.size() == 6);
    CHECK(l[0].x == 0);
    CHECK(l[0].y == buffer_trace_y(0.1f, 100));
    CHECK(l[1].x == 60); // held back to 70 s
    CHECK(l[2].x == 60); // then the step
    CHECK(l[2].y == buffer_trace_y(0.5f, 100));
    CHECK(l[5].x == 120); // the oldest, held to the window's start
    // Each step is judged by its own reading, not the newest; the step between two takes
    // the worse.
    CHECK(l[1].status == ClogMeterStatus::Ok);
    CHECK(l[3].status == ClogMeterStatus::Ok);
    CHECK(l[4].status == ClogMeterStatus::Warning);
    CHECK(buffer_trace_segment_status(l[2], l[3]) == ClogMeterStatus::Ok);
    CHECK(buffer_trace_segment_status(l[3], l[4]) == ClogMeterStatus::Warning);
    CHECK(buffer_trace_segment_status(l[4], l[5]) == ClogMeterStatus::Warning);

    // A gap breaks the line.
    const auto gapped =
        buffer_trace_polylines({{40000, 0.0f, true}, {70000, 0.0f, false}}, 100000, 120, 100);
    REQUIRE(gapped.size() == 1);
    CHECK(gapped[0].front().x == 60);
    CHECK(gapped[0].back().x == 120);

    // A fill point plots pressure and keeps its own severity: 20 would be a Fault on the
    // bias scale, and is Ok here.
    BufferTracePoint older;
    older.t_ms = 40000;
    older.valid = true;
    older.gauge = BufferGauge::Fill;
    older.fill_pct = 20;
    BufferTracePoint newer = older;
    newer.t_ms = 70000;
    newer.fill_pct = 97;
    newer.status = ClogMeterStatus::Fault;
    const auto fill = buffer_trace_polylines({older, newer}, 100000, 120, 101);
    REQUIRE(fill.size() == 1);
    REQUIRE(fill[0].size() == 4);
    CHECK(fill[0][0].y == buffer_fill_trace_y(97, 101));
    CHECK(fill[0][0].status == ClogMeterStatus::Fault);
    CHECK(fill[0][2].y == buffer_fill_trace_y(20, 101));
    CHECK(fill[0][2].status == ClogMeterStatus::Ok);
}

TEST_CASE("buffer_trace_unrecorded_x: the minute not yet recorded", "[buffer][trace][geometry]") {
    constexpr int64_t now = 100000;
    CHECK(buffer_trace_unrecorded_x({}, now, 120) == 0);
    CHECK(buffer_trace_unrecorded_x({{now, 0.1f, true}}, now, 120) == 0);
    CHECK(buffer_trace_unrecorded_x({{now - 10000, 0.1f, true}}, now, 120) == 20);
    CHECK(buffer_trace_unrecorded_x({{now - 60000, 0.1f, true}}, now, 120) == 120);
}

// Fill gauge in the same 24 x 114 box: housing y 7..107, the track it fills is
// y 9..105 (96 px), 0% at y = 105 and 100% at y = 9.
TEST_CASE("buffer_fill_geometry: the fill rises from the bottom in proportion",
          "[buffer][slider][geometry][fill]") {
    const auto g0 = buffer_fill_geometry(0, -1, kW, kH);
    const auto g50 = buffer_fill_geometry(50, -1, kW, kH);
    const auto g100 = buffer_fill_geometry(100, -1, kW, kH);
    const int bottom = g0.track.y + g0.track.h;

    CHECK(g0.fill.h == 0);
    CHECK(g50.fill.h == g50.track.h / 2);
    CHECK(g100.fill.h == g100.track.h);
    for (const auto& g : {g0, g50, g100}) {
        CHECK(g.fill.y + g.fill.h == bottom); // anchored at the bottom
        CHECK(g.fill.x == g.track.x);
        CHECK(g.fill.w == g.track.w);
    }
    CHECK(g100.fill.y == g100.track.y);
    CHECK(g50.fill.h > buffer_fill_geometry(25, -1, kW, kH).fill.h);
}
