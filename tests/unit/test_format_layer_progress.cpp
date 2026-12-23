// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "display_format.h"

#include "../catch_amalgamated.hpp"

using helix::display_format::format_layer_progress_compact;
using helix::display_format::format_layer_z;

// The strings stay translation-neutral: their width is the row's budget.
TEST_CASE_METHOD(HelixTestFixture, "compact layer progress shows count, known total and Z",
                 "[format][layer]") {
    const struct {
        int layer, total;
        bool exact;
        int z_centimm;
        const char* want;
    } rows[] = {
        {42, 213, true, 0, "42 / 213"},
        // No layer count from the slicer: "7 / 0" would be worse than no total.
        {7, 0, true, 0, "7"},
        {7, -1, true, 0, "7"},
        {42, 213, false, 0, "~42 / 213"},
        {7, 0, false, 0, "~7"},
        {474, 1334, true, 5540, "474 / 1334 · 55.4mm"},
        {42, 213, false, 2450, "~42 / 213 · 24.5mm"},
        {7, 0, true, 1005, "7 · 10.1mm"},
        {42, 213, true, -5, "42 / 213"},
    };
    for (const auto& row : rows) {
        INFO(row.want);
        CHECK(format_layer_progress_compact(row.layer, row.total, row.exact, row.z_centimm) ==
              row.want);
    }
    CHECK(format_layer_z(2400) == "· 24.0mm");
    CHECK(format_layer_z(1005) == "· 10.1mm");
    CHECK(format_layer_z(0).empty());
    CHECK(format_layer_z(-5).empty());
}
