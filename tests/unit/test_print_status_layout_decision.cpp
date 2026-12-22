// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_layout_decision.cpp
 * @brief Print-status exclude side-list geometry and action-row fit
 *        (prestonbrown/helixscreen#1203)
 */

#include "print_status_layout_decision.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

// 0 px means "use height_pct": a measured height of 0 would be a list nobody can reach.
TEST_CASE("exclude side list geometry", "[print-status][portrait][layout-decision]") {
    struct Row {
        const char* name;
        bool portrait;
        int32_t controls_h, content_h, gap, room_h;
        int width_pct, height_pct, height_px;
        bool anchor_bottom;
    };
    // 44% is ~4/9, the controls column's share of a landscape row. Portrait is full width.
    const Row rows[] = {
        {"landscape", false, 0, 0, 0, 0, 44, 100, 0, false},
        {"landscape ignores measurements", false, 300, 1000, 12, 0, 44, 100, 0, false},
        {"portrait covers the controls and gap", true, 300, 1000, 12, 0, 100,
         kPortraitSideListFallbackPct, 312, true},
        {"unmeasured", true, 0, 0, 0, 0, 100, kPortraitSideListFallbackPct, 0, true},
        {"short controls take the floor", true, 60, 1300, 12, 0, 100, kPortraitSideListFallbackPct,
         kMinSideListHeightPx, true},
        {"tall controls leave some map", true, 900, 1000, 12, 0, 100, kPortraitSideListFallbackPct,
         1000 * kMaxSideListCoveragePct / 100, true},
        {"measured room is the ceiling", true, 600, 1000, 12, 590, 100,
         kPortraitSideListFallbackPct, 590, true},
        {"room does not stretch short controls", true, 300, 1000, 12, 590, 100,
         kPortraitSideListFallbackPct, 312, true},
        {"ceiling beats the floor", true, 10, 200, 0, 0, 100, kPortraitSideListFallbackPct,
         200 * kMaxSideListCoveragePct / 100, true},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        const auto g = exclude_side_list_geometry(row.portrait, row.controls_h, row.content_h,
                                                  row.gap, row.room_h);
        CHECK(g.width_pct == row.width_pct);
        CHECK(g.anchor_bottom == row.anchor_bottom);
        CHECK(g.height_px == row.height_px);
        if (!row.portrait || row.height_px == 0) {
            CHECK(g.height_pct == row.height_pct);
        }
    }
    CHECK(portrait_side_list_height(0, 1000, 12) == 0);
    CHECK(portrait_side_list_height(300, 0, 12) == 0);
    CHECK(portrait_side_list_height(-5, 1000, 12) == 0);
    static_assert(1000 * kMaxSideListCoveragePct / 100 < 1000, "something is left for the map");
    static_assert(200 * kMaxSideListCoveragePct / 100 < kMinSideListHeightPx,
                  "the ceiling-beats-floor row needs a ceiling under the floor");
}

TEST_CASE("action_row_fits: side-by-side widths and gaps against the row",
          "[print_status][layout]") {
    const int32_t three[] = {100, 80, 90};
    // 100 + 80 + 90 + 2 gaps of 7 = 284
    CHECK(action_row_fits(284, 7, three, 3));
    CHECK_FALSE(action_row_fits(283, 7, three, 3));
    // One button needs no gap.
    const int32_t one[] = {120};
    CHECK(action_row_fits(120, 50, one, 1));
    CHECK_FALSE(action_row_fits(119, 50, one, 1));
    // An empty row always fits.
    CHECK(action_row_fits(0, 7, nullptr, 0));
}
