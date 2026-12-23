// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_grid_edit_press_motion.cpp
 * @brief The pure swipe-or-grab rule for an edit-mode press on a widget, and
 * the pointer history it reads, against touch traces recorded on a tablet.
 */

#include "grid_edit_press_motion.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::decide_press_motion;
using helix::kFlickLiftWindowMs;
using helix::kPressStillRadiusMm;
using helix::PressMotion;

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
        {"graph, left and up", {{0, 0, 0}, {0, 0, 0}, {6, 0, 0}, {36, -22, -12}}},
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

} // namespace

TEST_CASE("press motion: a recorded flick swipes on its lift, and grabs when held",
          "[grid_edit][press_motion]") {
    for (const Trace& flick : recorded_flicks()) {
        INFO(flick.name);
        const PressMotionTracker t = replay(flick.samples);
        const uint32_t last = kDown + flick.samples.back().ms;
        auto decide = [&](uint32_t at, bool released) {
            return decide_press_motion(t.input(at, kRefPxPerMm, released));
        };
        // Down at its last read: the speed at the threshold crossing decides nothing.
        CHECK(decide(last, false) == PressMotion::Pending);
        // Lifted one read later, where a flick's lift lands.
        CHECK(decide(last + 33, true) == PressMotion::Swipe);
        const uint32_t open = t.motion_start_tick();
        CHECK(decide(open + kFlickLiftWindowMs - 1, false) == PressMotion::Pending);
        CHECK(decide(open + kFlickLiftWindowMs, false) == PressMotion::Grab);
    }
}
