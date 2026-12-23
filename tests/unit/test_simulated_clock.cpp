// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_simulated_clock.cpp
 * @brief The --sim-speed factor behind the mock printer
 */

#include "../test_helpers/scoped_runtime_config.h"
#include "runtime_config.h"
#include "simulated_clock.h"

#include <chrono>

#include "../catch_amalgamated.hpp"

using helix::sim::SimSpeed;

TEST_CASE("SimSpeed: a faster sim shortens waits and multiplies progress",
          "[sim][simclock][clamp][direction]") {
    const auto fast = SimSpeed::of(10.0);
    CHECK(fast.shorten_wait_ms(2000) == 200);
    CHECK(fast.shorten_wait_seconds(60.0) == Catch::Approx(6.0));
    CHECK(fast.accelerate_progress(2000.0) == Catch::Approx(20000.0));
    CHECK(fast.accelerate_progress(std::chrono::seconds(1)) == std::chrono::seconds(10));
    // A wait never rounds down to a busy-spin.
    CHECK(SimSpeed::of(1000.0).shorten_wait_ms(5) == 1);

    for (double slow : {0.5, 0.0, -5.0}) {
        CAPTURE(slow);
        CHECK(SimSpeed::of(slow).factor() == Catch::Approx(helix::sim::kMinSpeed));
    }

    ScopedRuntimeConfig restore;
    get_runtime_config()->sim_speedup = 25.0; // --sim-speed
    CHECK(SimSpeed::global().factor() == Catch::Approx(25.0));
}
