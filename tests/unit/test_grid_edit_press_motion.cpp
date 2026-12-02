// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_grid_edit_press_motion.cpp
 * @brief The pure swipe-or-grab rule for an edit-mode press on a widget, and
 * the pointer history it reads.
 */

#include "grid_edit_press_motion.h"

#include <limits>

#include "../catch_amalgamated.hpp"

using helix::classify_press_motion;
using helix::kSwipeRecentWindowMs;
using helix::PressMotion;
using helix::PressMotionInput;
using helix::PressMotionTracker;

namespace {

/// 160 DPI, the density UI pixels are authored at.
constexpr double kRefPxPerMm = 160.0 / 25.4;

PressMotionInput motion(int dx, int dy, uint32_t ms, int rdx, int rdy, uint32_t rms,
                        double px_per_mm = kRefPxPerMm) {
    PressMotionInput in;
    in.travel_dx = dx;
    in.travel_dy = dy;
    in.elapsed_ms = ms;
    in.recent_dx = rdx;
    in.recent_dy = rdy;
    in.recent_ms = rms;
    in.px_per_mm = px_per_mm;
    return in;
}

} // namespace

TEST_CASE("press motion: speed decides swipe or grab", "[grid_edit][press_motion]") {
    struct Row {
        const char* name;
        PressMotionInput in;
        PressMotion expected;
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    // 160 DPI: 120 mm/s is 756 px/s, 25 px in one 33 ms read.
    const Row rows[] = {
        {"a drag that eases past the threshold", motion(13, 0, 99, 13, 0, 66), PressMotion::Grab},
        {"a flick that crosses the threshold at once", motion(13, 0, 15, 13, 0, 15),
         PressMotion::Swipe},
        {"a flick that covers a read's worth fast", motion(40, 0, 33, 40, 0, 33),
         PressMotion::Swipe},
        {"a rest, then a flick: only the recent speed is high", motion(30, 0, 400, 30, 0, 33),
         PressMotion::Swipe},
        {"travel with no time elapsed", motion(13, 0, 0, 0, 0, 0), PressMotion::Swipe},
        {"vertical travel counts like horizontal", motion(0, 40, 33, 0, 40, 33),
         PressMotion::Swipe},
        {"diagonal speed is the vector's length", motion(18, 18, 33, 18, 18, 33),
         PressMotion::Swipe},
        // The same pixels are slower on a denser panel.
        {"24 px a read on a 400 DPI surface", motion(24, 0, 33, 24, 0, 33, 400.0 / 25.4),
         PressMotion::Grab},
        {"24 px a read on a 76 DPI surface", motion(24, 0, 33, 24, 0, 33, 3.0), PressMotion::Swipe},
        // Boundary at 10 px/mm: 120 mm/s is 12 px in 10 ms.
        {"exactly the swipe speed", motion(12, 0, 10, 0, 0, 0, 10.0), PressMotion::Swipe},
        {"just under the swipe speed", motion(12, 0, 11, 0, 0, 0, 10.0), PressMotion::Grab},
        {"a recent window just under the swipe speed", motion(12, 0, 100, 12, 0, 11, 10.0),
         PressMotion::Grab},
        // An unknown density reads as 160 DPI: 24 px/33 ms is 115 mm/s, 26 is 125.
        {"no density, under the speed", motion(24, 0, 33, 24, 0, 33, 0.0), PressMotion::Grab},
        {"no density, over the speed", motion(26, 0, 33, 26, 0, 33, 0.0), PressMotion::Swipe},
        {"NaN density, over the speed", motion(26, 0, 33, 26, 0, 33, nan), PressMotion::Swipe},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(classify_press_motion(row.in) == row.expected);
    }
}

TEST_CASE("press motion: the tracker measures from the press and over the recent window",
          "[grid_edit][press_motion]") {
    PressMotionTracker t;

    SECTION("a gesture younger than the window measures recent from the press") {
        t.reset(100, 50, 1000);
        t.add(110, 50, 1033);
        const PressMotionInput in = t.input(kRefPxPerMm);
        CHECK(in.travel_dx == 10);
        CHECK(in.travel_dy == 0);
        CHECK(in.elapsed_ms == 33);
        CHECK(in.recent_dx == 10);
        CHECK(in.recent_ms == 33);
        CHECK(in.px_per_mm == kRefPxPerMm);
    }

    SECTION("the window starts at the newest sample at least its span old") {
        t.reset(0, 0, 0);
        t.add(0, 0, 33); // rest
        t.add(2, 0, 66); // rest, a little drift
        t.add(4, 1, 99); // newest sample >= 50 ms before the last
        t.add(30, 1, 132);
        t.add(60, 2, 150);
        const PressMotionInput in = t.input(kRefPxPerMm);
        CHECK(in.travel_dx == 60);
        CHECK(in.travel_dy == 2);
        CHECK(in.elapsed_ms == 150);
        CHECK(in.recent_dx == 56);
        CHECK(in.recent_dy == 1);
        CHECK(in.recent_ms == 51);
        static_assert(kSwipeRecentWindowMs == 50, "the samples above straddle a 50 ms window");
    }

    SECTION("a history too short for the window falls back to the press") {
        t.reset(0, 0, 0);
        // More samples than the ring holds, all inside the window.
        for (uint32_t i = 1; i <= 12; ++i) {
            t.add(static_cast<int>(i), 0, i * 3);
        }
        const PressMotionInput in = t.input(kRefPxPerMm);
        CHECK(in.recent_dx == 12);
        CHECK(in.recent_ms == 36);
        CHECK(in.elapsed_ms == 36);
    }

    SECTION("the samples read as offsets from the press-down, oldest first") {
        t.reset(100, 200, 5000);
        t.add(104, 199, 5016);
        t.add(130, 195, 5033);
        CHECK(t.samples_text() == "+0:0,0 +16:4,-1 +33:30,-5");
        CHECK(t.origin_tick() == 5000);
    }

    SECTION("reset forgets the previous press") {
        t.reset(0, 0, 0);
        t.add(500, 0, 10);
        t.reset(7, 8, 2000);
        t.add(9, 8, 2040);
        const PressMotionInput in = t.input(kRefPxPerMm);
        CHECK(in.travel_dx == 2);
        CHECK(in.elapsed_ms == 40);
        CHECK(in.recent_dx == 2);
        CHECK(in.recent_ms == 40);
    }
}
