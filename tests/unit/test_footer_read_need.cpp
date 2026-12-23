// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_footer_summary.h"

#include "../catch_amalgamated.hpp"

using helix::gcode::footer_read_need;

// Each answer is outstanding on its own: a cached tool set says nothing about colors or grams,
// and only an unknown tool set is worth reading a whole file for.
TEST_CASE("footer_read_need asks for what no other source answered", "[gcode][footer][need]") {
    const struct {
        bool tools_known, have_palette, have_grams;
        bool tools, palette, grams, full_scan;
    } rows[] = {
        {false, false, false, true, true, true, true},
        {true, false, false, false, true, true, false},
        {false, true, true, true, false, false, true},
        {true, true, false, false, false, true, false},
        {true, true, true, false, false, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.tools_known, row.have_palette, row.have_grams);
        const auto need = footer_read_need(row.tools_known, row.have_palette, row.have_grams);
        CHECK(need.tools == row.tools);
        CHECK(need.palette == row.palette);
        CHECK(need.grams == row.grams);
        CHECK(need.any() == (row.tools || row.palette || row.grams));
        CHECK(need.full_scan_justified() == row.full_scan);
    }
}
