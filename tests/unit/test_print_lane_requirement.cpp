// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The pre-print gate and the filament mapping card share this rule; callers branch on <= 1.

#include "print_start_checks.h"

#include <set>

#include "../catch_amalgamated.hpp"

using helix::print_lane_requirement;

TEST_CASE("lane requirement: the scanned tools, else the palette", "[print_start][lanes]") {
    struct Row {
        const char* name;
        std::set<int> tools_used;
        size_t palette, expected;
    };
    const Row rows[] = {
        // OrcaSlicer can list four palette colors for a print sliced against T1 alone.
        {"one tool scanned", {1}, 4, 1},
        {"two tools scanned", {0, 2}, 4, 2},
        {"not scanned yet: the palette", {}, 4, 4},
        {"not scanned, one color", {}, 1, 1},
        {"nothing known", {}, 0, 0},
        {"a single high tool is not a lane print", {3}, 8, 1},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(print_lane_requirement(row.tools_used, row.palette) == row.expected);
    }
}
