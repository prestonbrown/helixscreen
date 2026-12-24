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
