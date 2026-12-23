// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The AMS detail unit's projection, box, lid and sheen on the 800x480 numbers:
// spool 61, front face FL 10, FR 392, FT 101, FB 126, back wall 10 px taller.

#include "ui_ams_slot_layout.h"

#include "ams_tray_projection.h"

#include <cmath>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::tray;
using Catch::Approx;
using helix::ui::ams_stagger_label_width;
using helix::ui::ams_stagger_row;
using helix::ui::ams_stagger_row_height;
using helix::ui::AmsLabelRow;

TEST_CASE("tray projection: the spool grows until its unit fills the width", "[ams][tray]") {
    for (int lanes : {1, 4, 6, 8}) {
        for (float width : {200.0f, 277.0f, 416.0f}) {
            CAPTURE(lanes, width);
            const int32_t size = fit_spool_size(width, lanes, 400);
            CHECK(unit_width(lanes, (float)size) <= width);
            CHECK(unit_width(lanes, (float)(size + 1)) > width);
        }
    }
    // The cap holds when the width has room for more.
    CHECK(fit_spool_size(416.0f, 4, 96) == 96);
}

namespace {
/// A loose row at 800x480's sizes: 91 px spools at full size, each with 13 px of slack, and a
/// back lane's tube taking 20 px between two front spools.
helix::ui::AmsLooseSpoolSizes loose_sizes() {
    helix::ui::AmsLooseSpoolSizes s;
    s.full = 91;
    s.least = 36;
    s.slack = 13;
    s.tube = 20;
    return s;
}
} // namespace

TEST_CASE("spool rows: stagger when one row cannot hold full size, then scroll",
          "[ams][tray][stagger_spools]") {
    using helix::ui::calculate_ams_staggered_spool_row;
    struct Loose {
        int width, lanes, head;
        int rows;
        int pitch, scroll, spool; // -1: not pinned
    };
    // 36 px is the least usable spool apart; a back lane's tube takes 20 px between two fronts.
    const Loose loose[] = {
        {416, 4, 0, 1, -1, -1, -1},
        {416, 5, 0, 2, 69, 0, 91},
        {200, 3, 0, 2, -1, -1, -1},
        {100, 2, 0, 1, -1, -1, -1},
        {416, 9, 0, 2, 41, 0, 2 * 41 - 20},
        {416, 16, 0, 2, 36, 17 * 36, 2 * 36 - 20},
        // Heads 40 px apart need the lanes 40 apart: eleven of them scroll.
        {416, 10, 40, 2, -1, 0, -1},
        {416, 11, 40, 2, 40, 12 * 40, -1},
    };
    for (const Loose& r : loose) {
        CAPTURE(r.width, r.lanes, r.head);
        helix::ui::AmsLooseSpoolSizes s = loose_sizes();
        if (r.head > 0)
            s.head = r.head;
        const auto row = calculate_ams_staggered_spool_row(r.width, r.lanes, s);
        CHECK(row.layout.spool_rows == r.rows);
        if (r.pitch >= 0)
            CHECK(row.layout.slot_width - row.layout.overlap == r.pitch);
        if (r.scroll >= 0)
            CHECK(row.layout.content_width == r.scroll);
        if (r.spool >= 0)
            CHECK(row.spool == r.spool);
    }

    // The one-row layout of lanes held to a least pitch of 36.
    struct Tight {
        int width, lanes, pitch, scroll;
    };
    for (const Tight& r :
         {Tight{416, 11, 36, 432}, Tight{416, 64, 36, 2340}, Tight{100, 4, 36, 144}}) {
        CAPTURE(r.width, r.lanes);
        const AmsSlotLayout l = calculate_ams_slot_layout(r.width, r.lanes, 0, 36);
        CHECK(l.slot_width - l.overlap == r.pitch);
        CHECK(l.content_width == r.scroll);
    }
    const AmsSlotLayout ten = calculate_ams_slot_layout(416, 10, 0, 36);
    CHECK(ten.content_width == 0);
    CHECK(ten.slot_width == calculate_ams_slot_layout(416, 10).slot_width);

    // Odd lanes stand in the back row, and neighbors in different rows keep their whole slot.
    const AmsSlotLayout two = calculate_ams_staggered_spool_row(416, 5, loose_sizes()).layout;
    for (int lane = 0; lane < 4; ++lane) {
        CHECK(helix::ui::ams_slot_back_row(two, lane) == (lane % 2 == 1));
    }
    CHECK_FALSE(helix::ui::ams_slot_back_row(calculate_ams_slot_layout(416, 4), 1));
    const helix::ui::AmsSlotHitBand band = helix::ui::ams_slot_hit_band(two, 2, 5);
    CHECK(band.left_inset == 0);
    CHECK(band.right_inset == 0);
}

TEST_CASE("loose spool row: a back slot takes taps on its tube down the front row",
          "[ams][tray][stagger_spools]") {
    // A back slot spanning x 100..199, y 0..79, its tube 10 px either side of its middle.
    helix::ui::AmsSlotHitBand band;
    band.tube_drop = 90;
    band.tube_half = 10;
    CHECK(helix::ui::ams_slot_takes_tap(band, 100, 0, 199, 79, 150, 40));
    CHECK(helix::ui::ams_slot_takes_tap(band, 100, 0, 199, 79, 158, 120));
    CHECK_FALSE(helix::ui::ams_slot_takes_tap(band, 100, 0, 199, 79, 170, 120));
    CHECK_FALSE(helix::ui::ams_slot_takes_tap(band, 100, 0, 199, 79, 150, 180));
    // Its click area reaches out on every side for the strip; only the strip counts.
    CHECK_FALSE(helix::ui::ams_slot_takes_tap(band, 100, 0, 199, 79, 95, 40));
    CHECK_FALSE(helix::ui::ams_slot_takes_tap(band, 100, 0, 199, 79, 150, -5));
}

TEST_CASE("stagger rows and label width follow the breakpoint and lane count",
          "[ams][tray][stagger]") {
    // One line apart below the medium breakpoint, 1.5 lines from it up.
    struct Height {
        int line;
        UiBreakpoint bp;
        int height;
    };
    for (const Height& h :
         {Height{15, UiBreakpoint::Micro, 15}, Height{15, UiBreakpoint::Tiny, 15},
          Height{18, UiBreakpoint::Small, 18}, Height{22, UiBreakpoint::Medium, 33},
          Height{26, UiBreakpoint::XXLarge, 39}}) {
        CAPTURE(h.line, h.height);
        CHECK(ams_stagger_row_height(h.line, h.bp) == h.height);
    }
    for (int lh = 8; lh <= 40; ++lh) {
        for (int bp = 0; bp <= 6; ++bp)
            CHECK(ams_stagger_row_height(lh, as_breakpoint(bp)) >= lh);
    }

    struct Lane {
        UiBreakpoint bp;
        int lane, count, rows, row;
    };
    const Lane lanes[] = {
        // Below medium the lanes alternate between two rows.
        {UiBreakpoint::Micro, 0, 8, 2, 0},
        {UiBreakpoint::Micro, 1, 8, 2, 1},
        {UiBreakpoint::Tiny, 4, 5, 2, 0},
        {UiBreakpoint::Small, 3, 7, 2, 1},
        // From medium up: three rows from seven lanes (high, mid, low, mid, high), two from five.
        {UiBreakpoint::Medium, 0, 8, 3, 2},
        {UiBreakpoint::Medium, 1, 8, 3, 1},
        {UiBreakpoint::Medium, 2, 8, 3, 0},
        {UiBreakpoint::Medium, 3, 8, 3, 1},
        {UiBreakpoint::Medium, 4, 8, 3, 2},
        {UiBreakpoint::Large, 0, 5, 2, 1},
        {UiBreakpoint::Large, 1, 5, 2, 0},
        // Four or fewer stand in one row.
        {UiBreakpoint::Micro, 3, 4, 1, 0},
        {UiBreakpoint::XXLarge, 3, 4, 1, 0},
    };
    for (const Lane& l : lanes) {
        CAPTURE(l.lane, l.count, l.rows);
        const AmsLabelRow r = ams_stagger_row(l.lane, l.count, l.bp);
        CHECK(r.rows == l.rows);
        CHECK(r.row == l.row);
    }

    // Below medium a label keeps to its two-lane span.
    CHECK(ams_stagger_label_width(30, UiBreakpoint::Micro, 4) == 56);
    CHECK(ams_stagger_label_width(30, UiBreakpoint::Small, 4) == 56);
    CHECK(ams_stagger_label_width(30, UiBreakpoint::Medium, 4) == 0);
    CHECK(ams_stagger_label_width(0, UiBreakpoint::Micro, 4) == 0);
}

TEST_CASE("labels over a drawn unit take the fewest rows and never overlap",
          "[ams][tray][stagger][over-lane]") {
    using helix::ui::ams_over_lane_label_rows;
    const float x[4] = {0, 40, 80, 120};
    const int32_t fit[4] = {36, 36, 36, 36};
    const int32_t wide[4] = {60, 60, 60, 60};
    const int32_t wider[4] = {100, 100, 100, 100};
    CHECK(ams_over_lane_label_rows(x, fit, fit, 4, 4, -40, 160) == 1);
    CHECK(ams_over_lane_label_rows(x, wide, wide, 4, 4, -40, 160) == 2);
    CHECK(ams_over_lane_label_rows(x, wider, wider, 4, 4, -40, 160) == 3);
    // Held to two rows (a compact screen): the labels shorten instead of taking a third.
    CHECK(ams_over_lane_label_rows(x, wider, wider, 4, 4, -40, 160, 2) == 2);
    // Whole text first; labels too long for any rows keep the fewest that show a few characters.
    CHECK(ams_over_lane_label_rows(x, wide, fit, 4, 4, -40, 160) == 2);
    const int32_t huge[4] = {500, 500, 500, 500};
    CHECK(ams_over_lane_label_rows(x, huge, fit, 4, 4, -40, 160) == 1);
    // A label that meets only the row's end slides along it.
    const float lone[1] = {10};
    CHECK(ams_over_lane_label_rows(lone, wide, wide, 1, 6, 0, 200) == 1);
    // A wide label takes the room narrower neighbors leave when packed, else a second row.
    const float close[4] = {0, 22, 44, 66};
    const int32_t need[4] = {20, 20, 28, 20};
    CHECK(ams_over_lane_label_rows(close, need, need, 4, 2, -40, 110, 3, true) == 1);
    CHECK(ams_over_lane_label_rows(close, need, need, 4, 2, -40, 110) == 2);
    CHECK(ams_over_lane_label_rows(close, need, need, 4, 2, -10, 76, 3, true) == 2);

    struct Spans {
        const char* what;
        int n;
        float x[4];
        int row[4];
        int32_t need[4];
        float lo, hi;
        int gap;
        bool packed;
    };
    const Spans sets[] = {
        {"same row", 2, {0, 40}, {0, 0}, {100, 100}, -1000, 1000, 4, false},
        {"higher neighbor's tick", 2, {0, 40}, {0, 1}, {100, 100}, -1000, 1000, 4, false},
        {"crowded on one side", 2, {0, 20}, {0, 1}, {40, 10}, -1000, 1000, 4, false},
        {"at the row's end", 1, {10}, {0}, {40}, 0, 100, 4, false},
        {"packed", 4, {0, 22, 44, 66}, {0, 0, 0, 0}, {20, 20, 28, 20}, -40, 110, 2, true},
    };
    for (const Spans& t : sets) {
        CAPTURE(t.what);
        helix::ui::AmsLabelSpan s[4];
        helix::ui::ams_over_lane_label_spans(t.x, t.row, t.need, t.n, t.gap, t.lo, t.hi, s,
                                             t.packed);
        for (int k = 0; k < t.n; ++k) {
            CAPTURE(k);
            // Its own tick stays under it, inside the row.
            CHECK(s[k].left > 0);
            CHECK(s[k].right > 0);
            CHECK(t.x[k] - (float)s[k].left >= t.lo);
            CHECK(t.x[k] + (float)s[k].right <= t.hi);
            if (t.need[k] < 100)
                CHECK(s[k].left + s[k].right == t.need[k]);
            if (k == 0)
                continue;
            if (t.row[k] == t.row[k - 1])
                CHECK(t.x[k - 1] + (float)s[k - 1].right + 4 <= t.x[k] - (float)s[k].left);
            else
                CHECK(t.x[k - 1] + (float)s[k - 1].right < t.x[k]);
        }
        // The wide one stays nearest its own lane: its neighbors give way.
        if (t.packed)
            CHECK(std::abs(s[2].left - s[2].right) <= 4);
    }
}

TEST_CASE("lane badge: beside the drawn sensor block, clear of it and of the next lane's",
          "[ams][tray][badge]") {
    // A lane's sensor block and the next lane's (or the drawing's end) at a small screen's
    // drawing, a mid one's and a large one's, with the badge each draws there.
    struct Case {
        float x1, y1, x2, y2; // the block
        float right_limit;
        float badge;
        float gap;
    };
    const Case cases[] = {
        {30, 60, 36, 64, 54, 16, 2},      // 480x272: pitch about 24
        {70, 120, 81, 128, 117, 20, 2},   // 800x480
        {120, 200, 141, 212, 218, 34, 4}, // 1280x800
        {120, 200, 141, 212, 170, 34, 4}, // the last lane, near the drawing's end
    };
    for (const Case& c : cases) {
        CAPTURE(c.x1, c.right_limit, c.badge);
        const BadgeBesideMark b =
            badge_beside_mark(c.x2, (c.y1 + c.y2) / 2, c.badge, c.badge, c.gap, c.right_limit);
        // The drawn badge: scaled about its middle.
        const float half = c.badge * b.scale / 2;
        const float mid_x = b.origin.x + c.badge / 2, mid_y = b.origin.y + c.badge / 2;
        const float left = mid_x - half, right = mid_x + half;
        const float top = mid_y - half, bottom = mid_y + half;
        // Never over the block, nor past the next lane's block or the drawing's end.
        const bool overlaps = left < c.x2 && right > c.x1 && top < c.y2 && bottom > c.y1;
        CHECK_FALSE(overlaps);
        CHECK(right <= c.right_limit - c.gap + 0.01f);
        // Close beside it, so it reads as that lane's, and level with it.
        CHECK(left == Approx(c.x2 + c.gap));
        CHECK(mid_y == Approx((c.y1 + c.y2) / 2));
        CHECK(b.scale <= 1.0f);
    }
    // Room for the whole badge: it keeps its size.
    CHECK(badge_beside_mark(141, 206, 34, 34, 4, 218).scale == Approx(1.0f));
}
