// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Unit tests for the gcode-viewer renderer-stall watchdog decision logic.
//
// The watchdog self-heals a dropped lv_obj_invalidate() by force-invalidating
// when the solid cache is behind the print's target layer and not advancing.
// Under a persistent external failure (disk full, so a layer load fails) a
// consecutive-stall cap makes it give up and surface an error.

#include "ui_gcode_viewer.h"

#include "../lvgl_test_fixture.h"
#include "gcode_viewer_watchdog.h"

#include <filesystem>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::gcode_viewer::watchdog_evaluate;
using helix::gcode_viewer::WatchdogDecision;
using helix::gcode_viewer::WatchdogObservation;
using helix::test_access::gcode_viewer_set_watchdog_track;
using helix::test_access::gcode_viewer_watchdog_track;
using helix::test_access::GcodeViewerWatchdogTrack;

namespace {
constexpr int kNeverSampled = -2; // sentinel for "no previous observation"
constexpr int kMaxStallKicks = 30;
bool g_load_done = false;
} // namespace

TEST_CASE("watchdog: one tick decides from the observation", "[gcode_viewer][watchdog]") {
    const struct {
        const char* name;
        WatchdogObservation obs; // cached, target, prev_cached, prev_target, streak, visible
        bool kick;
        bool give_up;
        int streak;
    } rows[] = {
        {"first sample", {-1, 855, kNeverSampled, kNeverSampled, 0, true}, false, false, 0},
        {"caught up", {855, 855, 855, 855, 12, true}, false, false, 0},
        {"confirmed stall", {-1, 855, -1, 855, 0, true}, true, false, 1},
        {"progress since last tick", {40, 855, -1, 855, 29, true}, false, false, 0},
        {"part-drawn layer grew", {40, 855, 40, 855, 29, true, 2048, 1024}, false, false, 0},
        {"last allowed stall",
         {-1, 855, -1, 855, kMaxStallKicks - 1, true},
         false,
         true,
         kMaxStallKicks},
        // A hidden viewer is not drawn and its cache advances only while drawing, so a stall
        // there is expected, and it discards the streak instead of completing it.
        {"hidden", {-1, 855, -1, 855, kMaxStallKicks - 1, false}, false, false, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const WatchdogDecision d = watchdog_evaluate(row.obs, kMaxStallKicks);
        CHECK(d.kick == row.kick);
        CHECK(d.give_up == row.give_up);
        CHECK(d.stall_streak == row.streak);
    }
}

TEST_CASE("watchdog: a viewer shown again counts its stall from zero", "[gcode_viewer][watchdog]") {
    int streak = watchdog_evaluate({-1, 855, -1, 855, kMaxStallKicks - 1, false}, kMaxStallKicks)
                     .stall_streak;
    REQUIRE(streak == 0);

    // Visible and still stalled: a full run of kicks before it gives up.
    for (int tick = 1; tick <= kMaxStallKicks; ++tick) {
        CAPTURE(tick);
        const WatchdogDecision d =
            watchdog_evaluate({-1, 855, -1, 855, streak, true}, kMaxStallKicks);
        REQUIRE(d.kick == (tick < kMaxStallKicks));
        REQUIRE(d.give_up == (tick == kMaxStallKicks));
        streak = d.stall_streak;
    }
}

// The viewer restarts the watchdog for new content

TEST_CASE_METHOD(LVGLTestFixture, "watchdog: a new load starts from a fresh baseline",
                 "[gcode_viewer][watchdog]") {
    std::string path;
    for (const auto& prefix : {"", "../", "../../"}) {
        std::string candidate = std::string(prefix) + "assets/test_gcodes/SimpleCuraTest.gcode";
        if (std::filesystem::exists(candidate)) {
            path = candidate;
            break;
        }
    }
    REQUIRE_FALSE(path.empty()); // run helix-tests from the repo root

    lv_obj_t* viewer = helix::ui::gcode_viewer_create(test_screen());
    REQUIRE(viewer != nullptr);

    g_load_done = false;
    helix::ui::gcode_viewer_set_load_callback(
        viewer, [](lv_obj_t*, void*, bool) { g_load_done = true; }, nullptr);

    // One tick short of giving up on the previous file's stall.
    gcode_viewer_set_watchdog_track(viewer, {-1, 0, kMaxStallKicks - 1});

    helix::ui::gcode_viewer_load_file(viewer, path.c_str());

    const GcodeViewerWatchdogTrack track = gcode_viewer_watchdog_track(viewer);
    CHECK(track.prev_cached == kNeverSampled);
    CHECK(track.prev_target == kNeverSampled);
    CHECK(track.stall_streak == 0);

    REQUIRE(wait_until([] { return g_load_done; }, 30000));
    helix::ui::gcode_viewer_set_load_callback(viewer, nullptr, nullptr);
    helix::ui::gcode_viewer_clear(viewer);
    lv_obj_delete(viewer);
    process_lvgl(50);
}
