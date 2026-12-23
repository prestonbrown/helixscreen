// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_size_rung.cpp
 * @brief choose_size_rung() at every rung boundary, one pixel either side.
 *
 * Run with: ./build/bin/helix-tests "[size_rung]"
 */

#include "src/ui/panel_widgets/size_rung.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A widget that offers every rung up to Full.
constexpr RungNeeds kLadder{rung_box(40, 40),   rung_box(100, 40),  rung_box(40, 100),
                            rung_box(100, 100), rung_box(200, 100), rung_box(200, 200)};

} // namespace

TEST_CASE("choose_size_rung: picks the largest offered rung the box holds", "[size_rung]") {
    // No Cell rung, so Strip and Column compete.
    constexpr RungNeeds both{rung_box(10, 10), rung_box(50, 30), rung_box(30, 50)};
    constexpr RungNeeds strip_only{rung_box(10, 10), rung_box(50, 30)};
    constexpr RungNeeds column_only{rung_box(10, 10), RungBox{}, rung_box(30, 50)};
    constexpr RungNeeds sparse{rung_box(10, 10), RungBox{}, RungBox{},
                               RungBox{},        RungBox{}, rung_box(100, 100)};
    constexpr RungNeeds with_large{rung_box(10, 10),  RungBox{}, RungBox{},
                                   RungBox{},         RungBox{}, rung_box(100, 100),
                                   rung_box(300, 300)};
    struct Row {
        const RungNeeds& needs;
        int w;
        int h;
        SizeRung expected;
    };
    const Row rows[] = {
        // Every boundary flips on the exact pixel.
        {kLadder, 40, 40, SizeRung::Glance},
        {kLadder, 39, 40, SizeRung::Glance},
        {kLadder, 100, 40, SizeRung::Strip},
        {kLadder, 99, 40, SizeRung::Glance},
        {kLadder, 40, 100, SizeRung::Column},
        {kLadder, 40, 99, SizeRung::Glance},
        {kLadder, 100, 100, SizeRung::Cell},
        {kLadder, 99, 100, SizeRung::Column},
        {kLadder, 200, 100, SizeRung::Wide},
        {kLadder, 199, 100, SizeRung::Cell},
        {kLadder, 200, 200, SizeRung::Full},
        {kLadder, 199, 200, SizeRung::Cell},
        {kLadder, 500, 500, SizeRung::Full},
        // Between rungs (1.5x1, 1x2): the largest rung the box holds.
        {kLadder, 150, 100, SizeRung::Cell},
        {kLadder, 100, 160, SizeRung::Cell},
        // Holding both Strip and Column, the box's aspect decides.
        {both, 60, 55, SizeRung::Strip},
        {both, 55, 60, SizeRung::Column},
        {both, 60, 60, SizeRung::Strip},
        // Holding only one, it is taken whatever the aspect.
        {strip_only, 55, 90, SizeRung::Strip},
        {column_only, 90, 55, SizeRung::Column},
        // A rung the widget does not offer is never chosen.
        {sparse, 99, 99, SizeRung::Glance},
        {sparse, 100, 100, SizeRung::Full},
        {sparse, 900, 900, SizeRung::Full},
        {with_large, 299, 300, SizeRung::Full},
        {with_large, 300, 300, SizeRung::Large},
    };
    for (const auto& r : rows) {
        INFO(r.w << "x" << r.h);
        CHECK(choose_size_rung(r.w, r.h, r.needs) == r.expected);
    }

    CHECK_FALSE(holds_any_rung(39, 40, kLadder));
    CHECK_FALSE(holds_any_rung(40, 39, kLadder));
    CHECK(holds_any_rung(40, 40, kLadder));
    CHECK_FALSE(holds_any_rung(1000, 1000, RungNeeds{}));
}
