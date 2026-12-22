// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_grid_cell_metrics.cpp
 * @brief Track geometry for the home widget grid.
 *
 * LVGL lays LV_GRID_FR(1) tracks out as (content - (n-1)*gutter) / n, with
 * track i starting at i * (track + gutter). These tests pin that arithmetic
 * against hand-computed values so a caller cannot silently go back to the
 * gutter-blind content/n form.
 */

#include "grid_layout.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("grid_cell_metrics: tracks and gutters fill the content", "[grid_metrics][grid]") {
    for (int cols : {2, 3, 6, 8, 14, 17}) {
        CellMetrics m = grid_cell_metrics(480, 272, cols, 4, 5);
        INFO("cols=" << cols << " cell_w=" << m.cell_w);
        REQUIRE(grid_track_origin(m.cell_w, m.gutter, 0) == Catch::Approx(0.0f));
        REQUIRE(grid_track_origin(m.cell_w, m.gutter, 1) == Catch::Approx(m.cell_w + 5.0f));
        // A span swallows its interior gutters; a full-width span is the whole content.
        REQUIRE(grid_track_extent(m.cell_w, m.gutter, 2) == Catch::Approx(2 * m.cell_w + 5.0f));
        REQUIRE(grid_track_extent(m.cell_w, m.gutter, cols) == Catch::Approx(480.0f));
    }

    // 6 columns in 480px with 4px gutters leave 460px; 4 rows in 272px leave 260px.
    CellMetrics m = grid_cell_metrics(480, 272, 6, 4, 4);
    REQUIRE(m.cell_w == Catch::Approx(460.0f / 6.0f));
    REQUIRE(m.cell_h == Catch::Approx(65.0f));

    REQUIRE(grid_cell_metrics(480, 272, 0, 4, 4).cell_w == Catch::Approx(0.0f));
    REQUIRE(grid_cell_metrics(480, 272, 6, 0, 4).cell_h == Catch::Approx(0.0f));
    REQUIRE(grid_cell_metrics(0, 0, 6, 4, 4).cell_w == Catch::Approx(0.0f));
    // A gutter larger than the content clamps to zero, not negative.
    CHECK(grid_cell_metrics(20, 20, 6, 6, 40).cell_w >= 0.0f);
    CHECK(grid_cell_metrics(20, 20, 6, 6, 40).cell_h >= 0.0f);
}

TEST_CASE("grid_count_tracks: counts to the terminator", "[grid_metrics][grid]") {
    const int32_t four[] = {LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1), LV_GRID_FR(1),
                            LV_GRID_TEMPLATE_LAST};
    REQUIRE(grid_count_tracks(four) == 4);

    const int32_t one[] = {LV_GRID_FR(1), LV_GRID_TEMPLATE_LAST};
    REQUIRE(grid_count_tracks(one) == 1);

    const int32_t none[] = {LV_GRID_TEMPLATE_LAST};
    REQUIRE(grid_count_tracks(none) == 0);
}

TEST_CASE("grid_count_tracks: null and unterminated are invalid, not crashes",
          "[grid_metrics][grid]") {
    REQUIRE(grid_count_tracks(nullptr) == 0);

    // No terminator within the cap: report invalid rather than walking off the heap.
    std::vector<int32_t> runaway(300, LV_GRID_FR(1));
    REQUIRE(grid_count_tracks(runaway.data()) == 0);
}
