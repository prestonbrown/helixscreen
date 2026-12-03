// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_grid_edit_press_motion.cpp
 * @brief The pure swipe-or-grab rule for an edit-mode press on a widget, and
 * the pointer history it reads, against touch traces recorded on a tablet.
 */

#include "grid_edit_press_motion.h"

#include <limits>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::decide_press_motion;
using helix::kFlickLiftWindowMs;
using helix::kPressStillRadiusMm;
using helix::PressMotion;
using helix::PressMotionInput;
using helix::PressMotionTracker;

namespace {

/// 160 DPI: the density UI pixels are authored at, and the traces' display's.
constexpr double kRefPxPerMm = 160.0 / 25.4;

/// One touch read: ms after press-down, and offset from the press-down point.
struct TraceSample {
    uint32_t ms;
    int dx;
    int dy;
};

struct Trace {
    const char* name;
    std::vector<TraceSample> samples; ///< Press-down at +0:0,0 first
};

/// Flicks on the AMS and temperature graph tiles of a Fire HD 10 at 160 LVGL
/// DPI, as its decision log printed them: each rests on the tile, then crosses
/// the 12 px threshold in one 30 Hz read.
const std::vector<Trace>& recorded_flicks() {
    static const std::vector<Trace> flicks = {
        {"right, after 38 ms at rest", {{0, 0, 0}, {0, 0, 1}, {5, 0, 1}, {38, 0, 1}, {71, 23, -7}}},
        {"left, easing off the rest",
         {{0, 0, 0},
          {0, 0, 0},
          {5, 0, 0},
          {36, -4, -2},
          {36, -3, -2},
          {41, -3, -2},
          {57, -18, -7}}},
        {"right, after 41 ms at rest", {{0, 0, 0}, {0, 0, 0}, {5, 0, 0}, {41, 0, 0}, {68, 22, -8}}},
        {"left, after 41 ms at rest", {{0, 0, 0}, {0, 0, 1}, {5, 0, 1}, {41, 0, 1}, {67, -20, -8}}},
        {"left, from the resize band",
         {{0, 0, 0}, {0, 0, 0}, {5, 0, 0}, {31, 0, 0}, {42, 0, 0}, {64, -24, -10}}},
        {"right, after 114 ms at rest",
         {{0, 0, 0}, {1, 0, 1}, {6, 0, 1}, {42, 0, 1}, {78, 0, 1}, {114, 0, 1}, {135, 17, -4}}},
        {"graph, left and up", {{0, 0, 0}, {0, 0, 0}, {6, 0, 0}, {36, -22, -12}}},
        {"graph, right in 5 ms", {{0, 0, 0}, {1, 0, 0}, {6, 0, 0}, {41, 0, 0}, {46, 49, -9}}},
        {"graph, up after 110 ms at rest",
         {{0, 0, 0},
          {0, 0, 0},
          {5, 0, 0},
          {40, 0, 0},
          {75, 0, 0},
          {89, 0, 0},
          {110, 0, 0},
          {124, -2, -38}}},
        {"graph, down and left",
         {{0, 0, 0}, {1, 0, 0}, {6, 0, 0}, {35, 0, 0}, {40, 0, 0}, {70, -13, 29}}},
    };
    return flicks;
}

constexpr uint32_t kDown = 10000; ///< Press-down tick for every replay

PressMotionTracker replay(const std::vector<TraceSample>& samples) {
    PressMotionTracker t;
    t.reset(500, 300, kDown, kPressStillRadiusMm * kRefPxPerMm);
    for (size_t i = 1; i < samples.size(); ++i) {
        t.add(500 + samples[i].dx, 300 + samples[i].dy, kDown + samples[i].ms);
    }
    return t;
}

/// A drag: rests @p rest_ms, then moves @p step_px right every 33 ms read
/// until @p until_ms.
std::vector<TraceSample> drag_trace(uint32_t rest_ms, int step_px, uint32_t until_ms) {
    std::vector<TraceSample> s = {{0, 0, 0}};
    int x = 0;
    for (uint32_t ms = 33; ms <= until_ms; ms += 33) {
        if (ms > rest_ms) {
            x += step_px;
        }
        s.push_back({ms, x, 0});
    }
    return s;
}

PressMotionInput press_input(int dx, int dy, uint32_t moving_ms, uint32_t since_ms, bool released,
                             double px_per_mm = kRefPxPerMm) {
    PressMotionInput in;
    in.moving_dx = dx;
    in.moving_dy = dy;
    in.moving_ms = moving_ms;
    in.since_motion_ms = since_ms;
    in.released = released;
    in.px_per_mm = px_per_mm;
    return in;
}

} // namespace

TEST_CASE("press motion: a recorded flick waits while down and swipes on its lift",
          "[grid_edit][press_motion]") {
    for (const Trace& flick : recorded_flicks()) {
        INFO(flick.name);
        const PressMotionTracker t = replay(flick.samples);
        const uint32_t last = kDown + flick.samples.back().ms;
        // Down at its last read: the speed at the threshold crossing decides nothing.
        CHECK(decide_press_motion(t.input(last, kRefPxPerMm, false)) == PressMotion::Pending);
        // Lifted one read later, where a flick's lift lands.
        CHECK(decide_press_motion(t.input(last + 33, kRefPxPerMm, true)) == PressMotion::Swipe);
    }
}

TEST_CASE("press motion: a finger still down when the lift window closes grabs",
          "[grid_edit][press_motion]") {
    SECTION("each recorded flick, held instead of lifted") {
        for (const Trace& flick : recorded_flicks()) {
            INFO(flick.name);
            const PressMotionTracker t = replay(flick.samples);
            const uint32_t open = t.motion_start_tick();
            CHECK(decide_press_motion(t.input(open + kFlickLiftWindowMs - 1, kRefPxPerMm, false)) ==
                  PressMotion::Pending);
            CHECK(decide_press_motion(t.input(open + kFlickLiftWindowMs, kRefPxPerMm, false)) ==
                  PressMotion::Grab);
        }
    }

    SECTION("drags that keep moving past the window") {
        struct DragCase {
            const char* name;
            uint32_t rest_ms;
            int step_px;
        };
        const DragCase drags[] = {
            {"a slow drag straight off the press", 0, 5},
            {"a brisk drag after a rest", 60, 25},
            {"a fast drag after a long rest", 300, 40},
        };
        for (const DragCase& d : drags) {
            INFO(d.name);
            const std::vector<TraceSample> s = drag_trace(d.rest_ms, d.step_px, d.rest_ms + 400);
            PressMotionTracker t;
            t.reset(500, 300, kDown, kPressStillRadiusMm * kRefPxPerMm);
            PressMotion verdict = PressMotion::Pending;
            uint32_t decided_at = 0;
            for (size_t i = 1; i < s.size() && verdict == PressMotion::Pending; ++i) {
                t.add(500 + s[i].dx, 300 + s[i].dy, kDown + s[i].ms);
                verdict = decide_press_motion(t.input(kDown + s[i].ms, kRefPxPerMm, false));
                decided_at = s[i].ms;
            }
            CHECK(verdict == PressMotion::Grab);
            // Decided within one read of the window closing.
            CHECK(decided_at - (t.motion_start_tick() - kDown) < kFlickLiftWindowMs + 33);
        }
    }
}

TEST_CASE("press motion: the rule's edges", "[grid_edit][press_motion]") {
    struct Row {
        const char* name;
        PressMotionInput in;
        PressMotion expected;
    };
    const double nan = std::numeric_limits<double>::quiet_NaN();
    // At 10 px/mm, 30 mm/s is 3 px in 10 ms.
    const Row rows[] = {
        {"down inside the window", press_input(40, 0, 33, 100, false), PressMotion::Pending},
        {"down at the window's close", press_input(40, 0, 33, kFlickLiftWindowMs, false),
         PressMotion::Grab},
        {"lifted at the window's close", press_input(40, 0, 33, kFlickLiftWindowMs, true),
         PressMotion::Grab},
        {"a crept nudge lifted in the window", press_input(13, 0, 140, 145, true),
         PressMotion::Grab},
        {"lifted at exactly the swipe speed", press_input(3, 0, 10, 20, true, 10.0),
         PressMotion::Swipe},
        {"lifted just under the swipe speed", press_input(3, 0, 11, 20, true, 10.0),
         PressMotion::Grab},
        {"vertical motion counts like horizontal", press_input(0, 3, 10, 20, true, 10.0),
         PressMotion::Swipe},
        {"diagonal speed is the vector's length", press_input(2, 2, 10, 20, true, 10.0),
         PressMotion::Grab},
        {"travel with no time between samples", press_input(13, 0, 0, 30, true),
         PressMotion::Swipe},
        {"no travel at all", press_input(0, 0, 0, 30, true), PressMotion::Grab},
        // An unknown density reads as 160 DPI: 30 mm/s is 6.3 px in 33 ms.
        {"no density, over the speed", press_input(7, 0, 33, 40, true, 0.0), PressMotion::Swipe},
        {"no density, under the speed", press_input(6, 0, 33, 40, true, 0.0), PressMotion::Grab},
        {"NaN density, over the speed", press_input(7, 0, 33, 40, true, nan), PressMotion::Swipe},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(decide_press_motion(row.in) == row.expected);
    }
}

TEST_CASE("press motion: a lone jitter sample past the radius starts no motion",
          "[grid_edit][press_motion]") {
    // A noisy panel's spike 4 px off a resting finger, at 30 Hz.
    PressMotionTracker t;
    const double radius = kPressStillRadiusMm * kRefPxPerMm;
    t.reset(0, 0, 0, radius);
    t.add(4, 0, 33);
    t.add(0, 0, 66);

    SECTION("a long rest, then a flick lifted at once, swipes") {
        t.add(0, 0, 400);
        t.add(-60, 0, 433);
        CHECK(decide_press_motion(t.input(433, kRefPxPerMm, true)) == PressMotion::Swipe);
    }
    SECTION("a quick flick measures from the rest, not the spike") {
        t.add(-40, 0, 99);
        const PressMotionInput in = t.input(99, kRefPxPerMm, true);
        CHECK(in.moving_ms == 33);
        CHECK(decide_press_motion(in) == PressMotion::Swipe);
    }
}

TEST_CASE("press motion: the window also closes from the threshold", "[grid_edit][press_motion]") {
    // A finger creeping under the radius per read keeps its resting point
    // with it; the threshold's clock still closes the window on it.
    PressMotionInput in;
    in.moving_dx = 2;
    in.moving_ms = 33;
    in.since_motion_ms = 33;
    in.since_threshold_ms = kFlickLiftWindowMs - 1;
    CHECK(decide_press_motion(in) == PressMotion::Pending);
    in.since_threshold_ms = kFlickLiftWindowMs;
    CHECK(decide_press_motion(in) == PressMotion::Grab);
}

TEST_CASE("press motion: the tracker opens the window at the last resting sample",
          "[grid_edit][press_motion]") {
    PressMotionTracker t;

    SECTION("jitter inside the radius is rest; the first sample past it is motion") {
        t.reset(100, 50, 1000, 3.0);
        t.add(101, 51, 1033); // 1.4 px: resting
        t.add(103, 50, 1066); // 3 px: resting, on the radius
        t.add(107, 50, 1099); // 4 px from the resting point: moving
        t.add(130, 52, 1132);
        CHECK(t.motion_start_tick() == 1066);
        const PressMotionInput in = t.input(1150, kRefPxPerMm, true);
        CHECK(in.moving_dx == 27);
        CHECK(in.moving_dy == 2);
        CHECK(in.moving_ms == 66);
        CHECK(in.since_motion_ms == 84);
        CHECK(in.released);
        CHECK(in.px_per_mm == kRefPxPerMm);
    }

    SECTION("a return inside the radius rests again") {
        t.reset(0, 0, 0, 3.0);
        t.add(20, 0, 33);
        CHECK(t.motion_start_tick() == 0);
        t.add(1, 0, 66);
        CHECK(t.motion_start_tick() == 66);
        CHECK(t.latest_x() == 1);
        CHECK(t.latest_y() == 0);
    }

    SECTION("the resting point slides with a finger that rolls") {
        t.reset(0, 0, 0, 3.0);
        t.add(2, 0, 33);
        t.add(4, 0, 66); // 4 px from the landing point, 2 from the rest
        CHECK(t.motion_start_tick() == 66);
        t.add(20, 0, 99);
        CHECK(t.motion_start_tick() == 66);
        CHECK(t.input(99, kRefPxPerMm, true).moving_dx == 16);
    }

    SECTION("a press that never moved measures nothing") {
        t.reset(5, 5, 200, 3.0);
        const PressMotionInput in = t.input(260, kRefPxPerMm, false);
        CHECK(in.moving_dx == 0);
        CHECK(in.moving_ms == 0);
        CHECK(in.since_motion_ms == 60);
    }

    SECTION("the samples read as offsets from the press-down, oldest first") {
        t.reset(100, 200, 5000, 3.0);
        t.add(104, 199, 5016);
        t.add(130, 195, 5033);
        CHECK(t.samples_text() == "+0:0,0 +16:4,-1 +33:30,-5");
        CHECK(t.origin_tick() == 5000);
    }

    SECTION("reset forgets the previous press") {
        t.reset(0, 0, 0, 3.0);
        t.add(500, 0, 10);
        t.reset(7, 8, 2000, 3.0);
        t.add(9, 8, 2040);
        CHECK(t.motion_start_tick() == 2040);
        CHECK(t.samples_text() == "+0:0,0 +40:2,0");
    }
}
