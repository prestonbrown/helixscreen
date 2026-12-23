// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Main-loop liveness. A deadlocked UI thread is invisible to the watchdog, so only the LVGL loop
// can prove it is alive. Time is a parameter of the detector: nothing here sleeps.

#include "../../include/main_loop_heartbeat.h"

#include <cstdint>

#include "../catch_amalgamated.hpp"

using helix::MainLoopHangDetector;
using helix::MainLoopHeartbeat;

namespace {
constexpr uint32_t kThresholdMs = 60000;
}

TEST_CASE("MainLoopHeartbeat is unarmed until the loop actually ticks", "[hang][heartbeat]") {
    MainLoopHeartbeat::reset();
    REQUIRE_FALSE(MainLoopHeartbeat::armed());
    REQUIRE(MainLoopHeartbeat::count() == 0);

    MainLoopHeartbeat::beat();

    REQUIRE(MainLoopHeartbeat::armed());
    REQUIRE(MainLoopHeartbeat::count() == 1);
    MainLoopHeartbeat::reset();
}

TEST_CASE("MainLoopHangDetector times a stuck loop from the last hold", "[hang][heartbeat]") {
    MainLoopHangDetector d(kThresholdMs);
    REQUIRE(d.sample(1, 0) == 0);

    // Hidden for ten minutes with the loop parked: no part of it is a stall.
    for (uint64_t t = 5000; t <= 600000; t += 5000) {
        d.hold(1, t);
    }
    CHECK(d.sample(1, 605000) == 0);

    // Shown again and still stuck: reported, timed from when it came back.
    CHECK(d.sample(1, 600000 + kThresholdMs - 1) == 0);
    CHECK(d.sample(1, 600000 + kThresholdMs) == kThresholdMs);

    // A hold after a report re-arms, and the parked time is not a recovered stall.
    d.hold(1, 700000);
    CHECK_FALSE(d.stalled());
    CHECK(d.sample(2, 705000) == 0);
    CHECK(d.recovered_stall_ms() == 0);
}
