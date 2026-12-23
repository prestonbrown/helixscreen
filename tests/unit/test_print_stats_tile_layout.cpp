// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_stats_tile_layout.cpp
 * @brief print_stats_content() and decide_print_stats_tile_layout()'s parts per rung. Rung
 * choice itself is choose_size_rung's (test_size_rung.cpp).
 *
 * Run with: ./build/bin/helix-tests "[print_stats_tile][layout]"
 */

#include "src/ui/panel_widgets/print_stats_tile_layout.h"

#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

RungNeeds synthetic_needs() {
    RungNeeds n;
    n.strip = rung_box(100, 40);
    n.cell = rung_box(100, 100);
    n.wide = rung_box(220, 100);
    n.full = rung_box(220, 220);
    return n;
}

PrintStatsTileLayoutInput input_for(int w, int h,
                                    PrintStatsContent content = PrintStatsContent::Activity,
                                    bool lifetime_known = true) {
    PrintStatsTileLayoutInput in;
    in.content_w = w;
    in.content_h = h;
    in.content = content;
    in.lifetime_known = lifetime_known;
    in.needs = synthetic_needs();
    in.count_line_w = 60;
    in.full_line_w = 200;
    in.support_line_h = 20;
    return in;
}

PrintStatsTileVerdict verdict_for(int w, int h,
                                  PrintStatsContent content = PrintStatsContent::Activity,
                                  bool lifetime_known = true) {
    return decide_print_stats_tile_layout(input_for(w, h, content, lifetime_known));
}

} // namespace

TEST_CASE("print stats tile: content follows what is known", "[print_stats_tile][layout]") {
    CHECK(print_stats_content(false, 5, 10) == PrintStatsContent::Loading);
    CHECK(print_stats_content(true, 0, -1) == PrintStatsContent::NoHistory);
    CHECK(print_stats_content(true, 0, 0) == PrintStatsContent::NoHistory);
    CHECK(print_stats_content(true, 0, 12) == PrintStatsContent::Activity);
    CHECK(print_stats_content(true, 3, -1) == PrintStatsContent::Activity);
}

TEST_CASE("print stats tile: parts shown per rung, content and known totals",
          "[print_stats_tile][layout]") {
    constexpr auto kAll = PrintStatsContent::Activity;
    constexpr auto kNone = PrintStatsSupport::None;
    constexpr auto kFull = PrintStatsSupport::Full;
    struct Row {
        int w, h;
        PrintStatsContent content;
        bool lifetime_known;
        bool bars, day_labels, side_by_side;
        PrintStatsSupport support;
    };
    const Row rows[] = {
        {100, 40, kAll, true, false, false, false, kNone},
        {100, 120, kAll, true, false, false, false, PrintStatsSupport::PrintsOnly},
        {220, 100, kAll, true, true, false, true, kFull},
        {220, 220, kAll, true, true, true, false, kFull},
        {100, 120, kAll, false, false, false, false, kNone},
        {220, 100, kAll, false, true, false, true, kNone},
        {220, 220, kAll, false, true, true, false, kNone},
        {220, 220, PrintStatsContent::Loading, true, false, false, false, kNone},
        {220, 220, PrintStatsContent::NoHistory, true, false, false, false, kNone},
    };
    for (const auto& row : rows) {
        INFO(row.w << "x" << row.h << " content " << static_cast<int>(row.content) << " known "
                   << row.lifetime_known);
        const auto v = verdict_for(row.w, row.h, row.content, row.lifetime_known);
        CHECK(v.show_bars == row.bars);
        CHECK(v.show_day_labels == row.day_labels);
        CHECK(v.support == row.support);
        if (row.content == kAll) {
            CHECK(v.side_by_side == row.side_by_side);
        }
    }
    CHECK(verdict_for(220, 220, PrintStatsContent::Loading).rung == SizeRung::Full);
}

TEST_CASE("print stats tile: the support line steps down rather than cut",
          "[print_stats_tile][layout]") {
    // Cell: the count needs its own line's height under the stacked hero.
    CHECK(verdict_for(100, 119).support == PrintStatsSupport::None);
    CHECK(verdict_for(100, 120).support == PrintStatsSupport::PrintsOnly);

    auto in = input_for(220, 100);
    in.full_line_w = 220;
    CHECK(decide_print_stats_tile_layout(in).support == PrintStatsSupport::Full);
    in.full_line_w = 221;
    CHECK(decide_print_stats_tile_layout(in).support == PrintStatsSupport::PrintsOnly);
    in.count_line_w = 221;
    CHECK(decide_print_stats_tile_layout(in).support == PrintStatsSupport::None);

    auto cell = input_for(100, 200);
    cell.count_line_w = 101;
    CHECK(decide_print_stats_tile_layout(cell).support == PrintStatsSupport::None);
}
