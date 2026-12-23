// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_speed_flow_layout.cpp
 * @brief decide_speed_flow_layout() at each rung boundary, idle and printing.
 *
 * The needs below are the boxes SpeedFlowWidget measured at the medium tier, in the
 * faces the labels draw in (icon_font_xs, font_xs/small/body/heading), and the budgets
 * are the content boxes of the tile sizes in the design's pixel-budget table (the
 * widget's chrome at medium is 9px on each axis).
 *
 * Run with: ./build/bin/helix-tests "[speed_flow][layout]"
 */

#include "src/ui/panel_widgets/speed_flow_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr RungNeeds kIdle{rung_box(33, 37), rung_box(86, 19),  rung_box(23, 73),
                          rung_box(71, 49), rung_box(107, 49), rung_box(72, 119)};
constexpr RungNeeds kPrinting{rung_box(33, 37), rung_box(86, 19),  rung_box(23, 73),
                              rung_box(71, 91), rung_box(194, 49), rung_box(162, 131)};
/// The measured readings, units included, standing in for the percentages on the three
/// small rungs. They are wider, so they cost a rung's width where the percentages fit.
constexpr RungNeeds kMeasured{rung_box(58, 37), rung_box(170, 19), rung_box(65, 73)};

constexpr int kChrome = 9;

SpeedFlowVerdict verdict_for(int w, int h, bool printing, bool physical = false) {
    return decide_speed_flow_layout(
        {w, h, printing, physical, printing ? kPrinting : kIdle, kMeasured});
}

/// The verdict for a tile box of the design's budget table.
SpeedFlowVerdict verdict_for_tile(int tile_w, int tile_h, bool printing, bool physical = false) {
    return verdict_for(tile_w - kChrome, tile_h - kChrome, printing, physical);
}

} // namespace

TEST_CASE("speed_flow layout: idle rung boundaries are exact", "[speed_flow][layout]") {
    CHECK(verdict_for(33, 37, false).rung == SizeRung::Glance);
    CHECK(verdict_for(86, 19, false).rung == SizeRung::Strip);
    CHECK(verdict_for(86, 18, false).rung == SizeRung::Glance);
    CHECK_FALSE(verdict_for(86, 18, false).fits);
    CHECK(verdict_for(23, 73, false).rung == SizeRung::Column);
    CHECK(verdict_for(71, 49, false).rung == SizeRung::Cell);
    CHECK(verdict_for(70, 49, false).rung == SizeRung::Glance);
    CHECK(verdict_for(86, 48, false).rung == SizeRung::Strip);
    CHECK(verdict_for(107, 49, false).rung == SizeRung::Wide);
    CHECK(verdict_for(106, 49, false).rung == SizeRung::Cell);
    CHECK(verdict_for(72, 119, false).rung == SizeRung::Full);
    CHECK(verdict_for(107, 118, false).rung == SizeRung::Wide);
}

TEST_CASE("speed_flow layout: printing needs more room at Cell, Wide and Full",
          "[speed_flow][layout]") {
    // The measured line under each value costs Cell height.
    CHECK(verdict_for(71, 91, true).rung == SizeRung::Cell);
    CHECK(verdict_for(71, 90, true).rung != SizeRung::Cell);
    // The measured reading at the right costs Wide width.
    CHECK(verdict_for(194, 49, true).rung == SizeRung::Wide);
    CHECK(verdict_for(193, 49, true).rung == SizeRung::Strip);
    // Steppers cost the Full box width and height.
    CHECK(verdict_for(162, 131, true).rung == SizeRung::Full);
    CHECK(verdict_for(161, 131, true).rung == SizeRung::Cell);
    CHECK(verdict_for(162, 130, true).rung == SizeRung::Cell);
    CHECK(verdict_for(194, 130, true).rung == SizeRung::Wide);
}

TEST_CASE("speed_flow layout: flags follow rung and state", "[speed_flow][layout]") {
    struct Row {
        int w, h;
        bool printing, physical;
        SizeRung rung;
        bool measured, value_measured, steppers;
    };
    const Row rows[] = {
        // idle never shows measured values or steppers, whatever the setting
        {72, 119, false, false, SizeRung::Full, false, false, false},
        {72, 119, false, true, SizeRung::Full, false, false, false},
        {33, 37, false, true, SizeRung::Glance, false, false, false},
        // printing, small rungs: only the physical-units setting swaps the value
        {33, 37, true, false, SizeRung::Glance, false, false, false},
        {58, 37, true, true, SizeRung::Glance, false, true, false},
        {57, 37, true, true, SizeRung::Glance, false, false, false},
        {170, 19, true, true, SizeRung::Strip, false, true, false},
        {169, 19, true, true, SizeRung::Strip, false, false, false},
        {65, 73, true, true, SizeRung::Column, false, true, false},
        {64, 73, true, true, SizeRung::Column, false, false, false},
        // printing at Cell and up: both shown, whatever the setting
        {71, 91, true, false, SizeRung::Cell, true, false, false},
        {71, 91, true, true, SizeRung::Cell, true, false, false},
        {194, 49, true, true, SizeRung::Wide, true, false, false},
        // steppers only at Full, only while printing
        {162, 131, true, false, SizeRung::Full, true, false, true},
        {400, 400, true, true, SizeRung::Full, true, false, true},
    };
    for (const auto& r : rows) {
        INFO(r.w << "x" << r.h << " printing=" << r.printing << " physical=" << r.physical);
        const auto v = verdict_for(r.w, r.h, r.printing, r.physical);
        CHECK(v.rung == r.rung);
        CHECK(v.show_measured == r.measured);
        CHECK(v.value_is_measured == r.value_measured);
        CHECK(v.show_steppers == r.steppers);
    }
}

TEST_CASE("speed_flow layout: nothing fits below Glance", "[speed_flow][layout]") {
    CHECK_FALSE(verdict_for(32, 37, false).fits);
    CHECK_FALSE(verdict_for(33, 36, false).fits);
    CHECK(verdict_for(33, 37, false).fits);
}
