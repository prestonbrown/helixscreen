// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Canvas height for the stacked portrait layout: square at most, wider than tall when
// vertical room is short, since a mesh squashed horizontally still reads.

#include "bed_mesh_portrait_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("portrait canvas height: flattened, floored, or 0 for undecidable inputs",
          "[bed-mesh][portrait][layout]") {
    struct Row {
        int32_t width, available, column;
        int32_t min_h, max_h;
    };
    const Row rows[] = {
        {480, 400, 400, 1, 479}, // the whole column is free: still wider than tall
        // 35% of the column outranks what is left over.
        {480, 200, 1000, 350, 350},
        // Square is the ceiling, over the floor's share of a tall column too.
        {50, 1000, 1000, 50, 50},
        // Before the first layout pass: 0 leaves the XML default in place.
        {0, 700, 700, 0, 0},
        {480, 0, 700, 0, 0},
        {480, 700, 0, 0, 0},
        {-1, -1, -1, 0, 0},
    };
    for (const Row& row : rows) {
        CAPTURE(row.width, row.available, row.column);
        const int32_t h = bed_mesh_portrait_canvas_height(row.width, row.available, row.column);
        CHECK(h >= row.min_h);
        CHECK(h <= row.max_h);
    }
}
