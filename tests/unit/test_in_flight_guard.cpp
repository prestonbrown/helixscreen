// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_in_flight_guard.cpp
 * @brief helix::InFlightGuard (#910). Stuck detection runs on an injected @c now.
 */

#include "in_flight_guard.h"

#include <chrono>

#include "../catch_amalgamated.hpp"

using helix::InFlightGuard;
using Result = helix::InFlightGuard::AcquireResult;
using Clock = helix::InFlightGuard::Clock;
using namespace std::chrono_literals;

TEST_CASE("InFlightGuard: release clears active and re-enables acquire", "[inflight]") {
    InFlightGuard g(30000ms);
    auto t0 = Clock::now();
    REQUIRE(g.try_acquire(false, t0) == Result::Acquired);

    g.release();
    REQUIRE(g.active() == false);

    REQUIRE(g.try_acquire(false, t0 + 1s) == Result::Acquired);
    REQUIRE(g.active() == true);
}

TEST_CASE("InFlightGuard: stuck request self-heals and re-bases started_at", "[inflight]") {
    InFlightGuard g(30000ms);
    auto t0 = Clock::now();
    REQUIRE(g.try_acquire(false, t0) == Result::Acquired);

    // 31s later the prior response is presumed lost — recover.
    auto t_stuck = t0 + 31s;
    REQUIRE(g.is_stuck(t_stuck) == true);
    REQUIRE(g.try_acquire(false, t_stuck) == Result::RecoveredStuck);
    REQUIRE(g.active() == true);

    // started_at was re-based to t_stuck: not stuck again until another 30s pass.
    REQUIRE(g.is_stuck(t_stuck + 5s) == false);
    REQUIRE(g.try_acquire(false, t_stuck + 5s) == Result::Skipped);
    REQUIRE(g.is_stuck(t_stuck + 30s) == true);
}

TEST_CASE("InFlightGuard: force acquires while active (not stuck) and bumps started_at",
          "[inflight]") {
    InFlightGuard g(30000ms);
    auto t0 = Clock::now();
    REQUIRE(g.try_acquire(false, t0) == Result::Acquired);

    // Under threshold, but force must proceed regardless.
    auto t1 = t0 + 5s;
    REQUIRE(g.try_acquire(/*force=*/true, t1) == Result::Acquired);
    REQUIRE(g.active() == true);

    // started_at bumped to t1: a non-forced acquire 5s later still skips (not yet stuck),
    // and staleness is measured from t1, not t0.
    REQUIRE(g.is_stuck(t1 + 5s) == false);
    REQUIRE(g.is_stuck(t0 + 31s) == false); // 26s past t1 — under threshold
    REQUIRE(g.is_stuck(t1 + 30s) == true);
}

TEST_CASE("InFlightGuard: stuck from exactly the threshold, not a millisecond before",
          "[inflight]") {
    InFlightGuard g(30000ms);
    auto t0 = Clock::now();
    REQUIRE(g.try_acquire(false, t0) == Result::Acquired);

    auto almost = t0 + 30s - 1ms;
    REQUIRE(g.is_stuck(almost) == false);
    REQUIRE(g.try_acquire(false, almost) == Result::Skipped);

    REQUIRE(g.is_stuck(t0 + 30s) == true);
    REQUIRE(g.try_acquire(false, t0 + 30s) == Result::RecoveredStuck);
}
