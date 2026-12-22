// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// fit_tile_grid: the grid shape for N equal tiles is the one whose tile clears
// the icon-plus-label minimum by the most, so the same tile count lays out
// differently in a wide, a tall and a large box.

#include "../test_helpers/sample_checks.h"
#include "tile_grid_fit.h"

#include "../catch_amalgamated.hpp"

using helix::ui::fit_tile_grid;
using helix::ui::TileGridFit;

namespace {

constexpr int kMinW = 76;
constexpr int kMinH = 56;
constexpr int kGap = 4;

TileGridFit fit(int count, int w, int h, int gap = kGap) {
    return fit_tile_grid(count, w, h, gap, gap, kMinW, kMinH);
}

} // namespace

TEST_CASE("fit_tile_grid picks the shape for a count and box", "[tile-grid-fit][calib-grid]") {
    struct Row {
        const char* name;
        int count, w, h, gap, cols, rows;
        bool fits;
    };
    // 333x153 is the 800x480 Controls card's grid.
    const Row rows[] = {
        {"landscape 1", 1, 333, 153, kGap, 1, 1, true},
        {"landscape 2", 2, 333, 153, kGap, 2, 1, true},
        {"landscape 3", 3, 333, 153, kGap, 3, 1, true},
        {"landscape 4", 4, 333, 153, kGap, 2, 2, true},
        {"landscape 5", 5, 333, 153, kGap, 3, 2, true},
        {"landscape 6", 6, 333, 153, kGap, 3, 2, true},
        {"landscape 7", 7, 333, 153, kGap, 4, 2, true},
        {"tall 6", 6, 200, 300, kGap, 2, 3, true},
        {"tall 7", 7, 200, 400, kGap, 2, 4, true},
        {"tall 4: the tighter axis decides", 4, 200, 300, kGap, 2, 2, true},
        {"wide 4", 4, 700, 200, kGap, 4, 1, true},
        // 4x2 and 3x2 give the same height-bound tile; the full grid wins.
        {"wide 6", 6, 700, 200, kGap, 3, 2, true},
        {"no room for labels", 6, 100, 60, kGap, 3, 2, false},
        {"no gap", 3, 240, 60, 0, 3, 1, true},
        {"the gap comes out of the tile", 3, 240, 60, 12, 3, 1, false},
        {"no tiles", 0, 333, 153, kGap, 1, 1, false},
        // More tiles than 4x4 holds: the widest grid, flagged as not fitting.
        {"crowded", 17, 2000, 2000, kGap, 4, 5, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const TileGridFit f = fit(row.count, row.w, row.h, row.gap);
        CHECK(f.cols == row.cols);
        CHECK(f.rows == row.rows);
        CHECK(f.fits == row.fits);
    }
    CHECK_FALSE(fit(5, 0, 0).fits); // unmeasured box

    // In a square box with a square minimum 1x2 and 2x1 tie exactly: more columns.
    const TileGridFit tie = fit_tile_grid(2, 400, 400, 0, 0, 50, 50);
    CHECK(tie.cols == 2);
    CHECK(tie.rows == 1);
    // Unequal gaps: tile_w loses the column gap, tile_h the row gap.
    const TileGridFit gaps = fit_tile_grid(4, 200, 100, 10, 20, 50, 30);
    REQUIRE(gaps.cols == 2);
    REQUIRE(gaps.rows == 2);
    CHECK(gaps.tile_w == 95);
    CHECK(gaps.tile_h == 40);
}

TEST_CASE("fit_tile_grid tile size plus gaps never exceeds the box",
          "[tile-grid-fit][calib-grid]") {
    // A narrow box with a large gap is where percentage widths overflow.
    helix::test::SampleChecks samples;
    std::size_t fits = 0;
    for (int count = 1; count <= 7; ++count) {
        for (int w : {150, 211, 266, 333}) {
            for (int h : {99, 153, 183, 300}) {
                for (int gap : {2, 6, 12}) {
                    const TileGridFit f = fit_tile_grid(count, w, h, gap, gap + 1, kMinW, kMinH);
                    ++fits;
                    const std::string label =
                        "count " + std::to_string(count) + " box " + std::to_string(w) + "x" +
                        std::to_string(h) + " gap " + std::to_string(gap) + " -> " +
                        std::to_string(f.cols) + "x" + std::to_string(f.rows) + " tiles " +
                        std::to_string(f.tile_w) + "x" + std::to_string(f.tile_h);
                    SAMPLE_CHECK(samples, f.cols * f.rows >= count, label);
                    SAMPLE_CHECK(samples, f.cols * f.tile_w + (f.cols - 1) * gap <= w, label);
                    SAMPLE_CHECK(samples, f.rows * f.tile_h + (f.rows - 1) * (gap + 1) <= h, label);
                    // Floored, not shrunk: one more pixel each would no longer fit.
                    SAMPLE_CHECK(samples, f.cols * (f.tile_w + 1) + (f.cols - 1) * gap > w, label);
                    SAMPLE_CHECK(samples, f.rows * (f.tile_h + 1) + (f.rows - 1) * (gap + 1) > h,
                                 label);
                }
            }
        }
    }
    samples.done(fits * 5);
}

TEST_CASE("fit_key_grid sizes near-square keys inside their cells",
          "[tile-grid-fit][motion-layout]") {
    struct Row {
        const char* name;
        double cols;
        int rows, w, h, key_w, key_h;
    };
    const Row rows[] = {
        {"height bound: widen only to 1.4x", 6, 2, 1200, 200, 140, 100},
        {"width bound", 4, 3, 400, 900, 100, 140},
        {"already near square", 4.5, 4, 450, 480, 100, 120},
        {"touch minimum lifts the height inside the row", 3, 2, 90, 120, 30, 48},
        {"a row shorter than the minimum keeps the row", 3, 2, 90, 60, 30, 30},
        {"no width", 3, 2, 0, 60, 0, -1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto fit = helix::ui::fit_key_grid(row.cols, row.rows, row.w, row.h, 48);
        CHECK(fit.key_w == row.key_w);
        if (row.key_h >= 0) {
            CHECK(fit.key_h == row.key_h);
        }
    }
}
