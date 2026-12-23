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

TEST_CASE("MainLoopHangDetector reports a stuck loop once, and again after it has moved",
          "[hang][heartbeat]") {
    MainLoopHangDetector d(kThresholdMs);

    // The first sample only seeds, however late: the monitor starts well after the process.
    REQUIRE(d.sample(1, 5000000) == 0);
    CHECK_FALSE(d.stalled());

    // Ten minutes of a healthy loop, sampled every 5 s like the real one.
    uint64_t count = 1;
    uint64_t t = 5000000;
    for (int i = 0; i < 120; ++i) {
        CHECK(d.sample(++count, t += 5000) == 0);
    }
    CHECK_FALSE(d.stalled());

    CHECK(d.sample(count, t + kThresholdMs - 1) == 0);
    CHECK(d.sample(count, t += kThresholdMs) == kThresholdMs);
    CHECK(d.stalled());
    // A wedged loop is sampled forever: one report, not one per sample.
    for (int i = 0; i < 100; ++i) {
        CHECK(d.sample(count, t += 5000) == 0);
    }
    CHECK(d.stalled());

    CHECK(d.sample(++count, t += 1000) == 0);
    CHECK_FALSE(d.stalled());
    CHECK(d.sample(count, t + kThresholdMs) == kThresholdMs);
}

TEST_CASE("MainLoopHangDetector gives a reported stall's real length once it ends",
          "[hang][heartbeat]") {
    MainLoopHangDetector d(kThresholdMs);

    REQUIRE(d.sample(1, 0) == 0);
    // A pause under the threshold has no length.
    REQUIRE(d.sample(1, 55000) == 0);
    REQUIRE(d.sample(2, 58000) == 0);
    CHECK(d.recovered_stall_ms() == 0);

    // The report reads just past the threshold however long the stall runs.
    REQUIRE(d.sample(2, 58000 + 60000) == 60000);
    for (uint64_t t = 123000; t <= 298000; t += 5000) {
        REQUIRE(d.sample(2, t) == 0);
        CHECK(d.recovered_stall_ms() == 0);
    }

    // The loop moves again: that sample alone carries the length.
    REQUIRE(d.sample(3, 303000) == 0);
    CHECK(d.recovered_stall_ms() == 303000 - 58000);

    REQUIRE(d.sample(4, 308000) == 0);
    CHECK(d.recovered_stall_ms() == 0);
}

TEST_CASE("MainLoopHangDetector takes a changed threshold, and 0 is off", "[hang][heartbeat]") {
    MainLoopHangDetector changed(kThresholdMs);
    changed.set_threshold_ms(10000);
    REQUIRE(changed.sample(1, 0) == 0);
    CHECK(changed.sample(1, 9000) == 0);
    CHECK(changed.sample(1, 10000) == 10000);

    MainLoopHangDetector off(0);
    REQUIRE(off.sample(1, 0) == 0);
    CHECK(off.sample(1, 3600000) == 0);
    CHECK_FALSE(off.stalled());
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
