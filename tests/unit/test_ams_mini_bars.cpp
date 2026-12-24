// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_mini_bars.cpp
 * @brief The bar view's layout: plan_ams_mini_bars() shows every lane when the
 * box has room for readable bars, keeps each unit whole and in order, boxes the
 * units, and drops whole units (never the active one) only when it must.
 */

#include "ui_ams_mini_status.h"

#include "../test_helpers/sample_checks.h"

#include <algorithm>
#include <numeric>
#include <optional>
#include <random>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::AmsMiniBarBoxes;
using helix::ui::AmsMiniBarMetrics;
using helix::ui::AmsMiniBarPlan;
using helix::ui::plan_ams_mini_bars;

namespace {

/// The home tile's bar metrics, with the bar width capped at @p max_bar_w.
AmsMiniBarMetrics metrics(int max_bar_w = 14) {
    AmsMiniBarMetrics m;
    m.gap = 2;
    m.unit_gap = 4;
    m.line_gap = 2;
    m.box_pad = 2;
    m.box_border = 1;
    m.status_h = 5;
    m.min_bar_w = 4;
    m.max_bar_w = max_bar_w;
    m.min_bar_h = 8;
    m.max_bar_h = 4 * max_bar_w;
    m.overflow_w = 16;
    return m;
}

/// The torture mock: five units, 16 lanes.
const std::vector<int> kTorture = {4, 2, 4, 2, 4};

struct Extent {
    int w = 0;
    int h = 0;
};

/// What each unit's box adds on each axis, both sides.
int box_extent(const AmsMiniBarPlan& p, const AmsMiniBarMetrics& m) {
    switch (p.boxes) {
    case AmsMiniBarBoxes::Every:
        return 2 * (m.box_pad + m.box_border);
    case AmsMiniBarBoxes::ActiveOnly:
        return 2 * m.box_border;
    case AmsMiniBarBoxes::None:
        return 0;
    }
    return 0;
}

/// Lanes the plan shows of @p unit.
int shown_of(const AmsMiniBarPlan& p, const std::vector<int>& lanes, int unit) {
    return unit == p.cut_unit ? p.cut_lanes : lanes[static_cast<size_t>(unit)];
}

/// What the plan takes, laid out the way the widget lays it out.
Extent extent(const AmsMiniBarPlan& p, const std::vector<int>& lanes, const AmsMiniBarMetrics& m) {
    Extent e;
    for (const auto& line : p.lines) {
        int w = 0;
        for (size_t i = 0; i < line.size(); ++i) {
            const int n = shown_of(p, lanes, line[i]);
            w += n * p.bar_w + (n - 1) * m.gap + box_extent(p, m);
            if (i > 0)
                w += m.unit_gap;
        }
        e.w = std::max(e.w, w);
    }
    const int lines = static_cast<int>(p.lines.size());
    e.h = lines * (p.bar_h + m.status_h + box_extent(p, m)) + std::max(0, lines - 1) * m.line_gap;
    return e;
}

std::vector<int> placed_units(const AmsMiniBarPlan& p) {
    std::vector<int> out;
    for (const auto& line : p.lines)
        out.insert(out.end(), line.begin(), line.end());
    return out;
}

int placed_lanes(const AmsMiniBarPlan& p, const std::vector<int>& lanes) {
    int n = 0;
    for (int u : placed_units(p))
        n += shown_of(p, lanes, u);
    return n;
}

} // namespace

TEST_CASE("ams_mini bars: every lane shows, units whole and in order, where the box has room",
          "[ams_mini][ams_mini_bars]") {
    constexpr auto Every = AmsMiniBarBoxes::Every;
    constexpr auto ActiveOnly = AmsMiniBarBoxes::ActiveOnly;
    constexpr auto Unboxed = AmsMiniBarBoxes::None;
    struct Row {
        const char* name;
        std::vector<int> lanes;
        int active;
        int max_bar_w;
        int w;
        int h;
        int one_line_h; // 0: the whole height
        std::optional<AmsMiniBarBoxes> boxes;
        size_t lines; // 0: any
    };
    const Row rows[] = {
        {"a 3x2 tile boxes every unit", kTorture, 2, 21, 168, 79, 0, Every, 0},
        {"16 lanes take two lines", kTorture, 2, 14, 108, 79, 0, {}, 0},
        {"one unit is never boxed", {4}, 0, 14, 108, 79, 0, Unboxed, 1},
        {"eight lanes in a 90px tile", {8}, -1, 11, 81, 60, 0, {}, 0},
        // Boxing every unit would leave the bars too short.
        {"800x480 2x1 tile", kTorture, 2, 13, 97, 32, 0, ActiveOnly, 0},
        {"no active unit", kTorture, -1, 13, 97, 32, 0, {}, 0},
        {"an absent unit", {4, 0, 4}, 0, 14, 108, 79, 0, {}, 0},
        {"stacked lines use the full height", kTorture, 2, 13, 97, 40, 32, {}, 2},
        {"one line keeps its margin", {4}, 0, 13, 97, 40, 32, {}, 1},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        auto m = metrics(row.max_bar_w);
        m.one_line_h = row.one_line_h;
        const AmsMiniBarPlan p = plan_ams_mini_bars(row.lanes, row.active, row.w, row.h, m);

        std::vector<int> present;
        for (size_t u = 0; u < row.lanes.size(); ++u)
            if (row.lanes[u] > 0)
                present.push_back(static_cast<int>(u));
        CHECK(placed_units(p) == present);
        CHECK(p.hidden_lanes == 0);
        CHECK(placed_lanes(p, row.lanes) == std::accumulate(row.lanes.begin(), row.lanes.end(), 0));
        CHECK(p.bar_h >= m.min_bar_h);
        const Extent e = extent(p, row.lanes, m);
        CHECK(e.w <= row.w);
        CHECK(e.h <= row.h);
        if (row.boxes)
            CHECK(p.boxes == *row.boxes);
        if (row.active < 0)
            CHECK(p.boxes != ActiveOnly);
        if (row.lines)
            CHECK(p.lines.size() == row.lines);
        // A single line stays inside the margin, or takes the tile's width cap.
        if (row.lines == 1 && row.one_line_h)
            CHECK(p.bar_h + m.status_h <= row.one_line_h);
        else if (row.lines == 1)
            CHECK(p.bar_w == m.max_bar_w);
    }
}

TEST_CASE("ams_mini bars: a cut unit keeps its active lane in view", "[ams_mini][ams_mini_bars]") {
    const auto m = metrics(8);
    // The same 12-gate ERCF, loaded on lane 10, which lies past the lanes that fit.
    const AmsMiniBarPlan p = plan_ams_mini_bars({12}, 0, 57, 40, m, 10);

    REQUIRE(p.cut_unit == 0);
    REQUIRE(p.cut_lanes < 10);
    CHECK(p.cut_first <= 10);
    CHECK(p.cut_first + p.cut_lanes > 10);
    CHECK(p.cut_first + p.cut_lanes <= 12);
    CHECK(p.hidden_lanes == 12 - p.cut_lanes);

    // An active lane among the first lanes, or none, keeps the window at the start.
    CHECK(plan_ams_mini_bars({12}, 0, 57, 40, m, 2).cut_first == 0);
    CHECK(plan_ams_mini_bars({12}, -1, 57, 40, m, -1).cut_first == 0);

    // The last lane active: the window ends at the unit's end.
    const AmsMiniBarPlan last = plan_ams_mini_bars({12}, 0, 57, 40, m, 11);
    CHECK(last.cut_first + last.cut_lanes == 12);
}

TEST_CASE("ams_mini bars: no plan leaves its box", "[ams_mini][ams_mini_bars]") {
    std::mt19937 rng(20261126);
    std::uniform_int_distribution<int> unit_count(1, 8);
    std::uniform_int_distribution<int> lane_count(0, 6);
    std::uniform_int_distribution<int> width(40, 260);
    std::uniform_int_distribution<int> height(16, 140);

    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    for (int trial = 0; trial < 500; ++trial) {
        std::vector<int> lanes(static_cast<size_t>(unit_count(rng)));
        for (int& n : lanes)
            n = lane_count(rng);
        if (std::accumulate(lanes.begin(), lanes.end(), 0) == 0)
            lanes[0] = 1;
        std::vector<int> present;
        for (size_t i = 0; i < lanes.size(); ++i)
            if (lanes[i] > 0)
                present.push_back(static_cast<int>(i));
        const int active =
            (trial % 3 == 0) ? -1 : present[static_cast<size_t>(trial) % present.size()];
        const int w = width(rng);
        const int h = height(rng);
        const auto m = metrics(std::clamp(w / 8, 4, 24));

        const AmsMiniBarPlan p = plan_ams_mini_bars(lanes, active, w, h, m);
        const std::string label =
            "trial " + std::to_string(trial) + " " + std::to_string(w) + "x" + std::to_string(h);
        expected += 9 + (active >= 0 ? 1 : 0);

        const int total = std::accumulate(lanes.begin(), lanes.end(), 0);
        SAMPLE_CHECK(samples, placed_lanes(p, lanes) + p.hidden_lanes == total, label);
        const std::vector<int> units = placed_units(p);
        SAMPLE_CHECK(samples, std::is_sorted(units.begin(), units.end()), label);
        if (active >= 0)
            SAMPLE_CHECK(samples, std::find(units.begin(), units.end(), active) != units.end(),
                         label);
        SAMPLE_CHECK(samples, p.bar_w <= m.max_bar_w, label);
        SAMPLE_CHECK(samples, p.bar_w * 3 <= p.bar_h * 2, label);
        SAMPLE_CHECK(samples, p.bar_h <= m.max_bar_h, label);

        const Extent e = extent(p, lanes, m);
        SAMPLE_CHECK(samples, e.w <= w - (p.hidden_lanes > 0 ? m.overflow_w : 0), label);
        SAMPLE_CHECK(samples, e.h <= h, label);
        SAMPLE_CHECK(samples, p.bar_w >= m.min_bar_w, label);
        SAMPLE_CHECK(samples, p.bar_h >= m.min_bar_h, label);
    }
    samples.done(expected);
}
