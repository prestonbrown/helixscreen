// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_span_fit.cpp
 * @brief grow_span_to_fit finds the nearest span a widget can actually draw.
 *
 * The resize clamp and the load path both ask this, so a break here reaches
 * both. Run with: ./build/bin/helix-tests "[span_fit]"
 */

#include "grid_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// One cell = 2 tracks of 50px with a 4px gutter, so span 2 is 104px.
constexpr CellMetrics kMetrics{50.0f, 50.0f, 4};

/// Accepts any box at least `min_w` x `min_h`. Monotonic, as fits_at must be.
auto min_box(int min_w, int min_h) {
    return [min_w, min_h](int w, int h) { return w >= min_w && h >= min_h; };
}

} // namespace

TEST_CASE("growth stops at the registry maximum", "[span_fit][1559]") {
    // Nothing this widget can be given is wide enough; it must stop at max
    // rather than loop or run past the grid.
    auto [c, r] = grow_span_to_fit(min_box(100000, 1), 2, 2, 8, 8, 2, 2, kMetrics);
    CHECK(c == 8);
    CHECK(r == 8);
}

// seat_grown_span: where a grown widget may sit without taking a neighbour's
// tracks. Run with: ./build/bin/helix-tests "[seat_grown]"

namespace {

bool overlaps(const TrackRect& a, const TrackRect& b) {
    return a.col < b.col + b.colspan && b.col < a.col + a.colspan && a.row < b.row + b.rowspan &&
           b.row < a.row + a.rowspan;
}

/// Accepts a candidate that stays clear of every rectangle in @p taken.
auto clear_of(std::vector<TrackRect> taken) {
    return [taken](const TrackRect& c) {
        for (const auto& t : taken) {
            if (overlaps(c, t)) {
                return false;
            }
        }
        return true;
    };
}

} // namespace

TEST_CASE("seat_grown_span: the shifted origin lands on the snap step", "[span_fit][seat_grown]") {
    // A whole-cell widget grown 2 -> 4 against the right edge shifts by 2, never 1.
    const TrackRect saved{2, 0, 2, 2};
    const auto r = seat_grown_span(saved, 4, 2, 4, 4, 2, 2, clear_of({}));
    CHECK(r.col == 0);
    CHECK(r.colspan == 4);
}
