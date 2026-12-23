// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "reactor_clock.h"

#include "../catch_amalgamated.hpp"

using helix::ReactorClock;

namespace {
ReactorClock::LocalClock::time_point at(double seconds) {
    return ReactorClock::LocalClock::time_point(
        std::chrono::duration_cast<ReactorClock::LocalClock::duration>(
            std::chrono::duration<double>(seconds)));
}
} // namespace

TEST_CASE("ReactorClock keeps the offset of its fastest frame", "[reactor_clock]") {
    ReactorClock clock;
    clock.observe(1000.0, at(5000.5)); // 0.5 s in flight
    clock.observe(1010.0, at(5010.1)); // 0.1 s in flight: the tighter bound
    clock.observe(1020.0, at(5022.0)); // 2 s late: a slow frame, not a new clock
    CHECK(*clock.reactor_now(at(5030.0)) == Catch::Approx(1029.9));
}

TEST_CASE("ReactorClock measures afresh when Klipper's clock restarts or changes base",
          "[reactor_clock]") {
    ReactorClock clock;
    clock.observe(90000.0, at(5000.0));

    SECTION("an eventtime that runs backwards: Klipper restarted") {
        clock.observe(12.0, at(5100.0));
        CHECK(*clock.reactor_now(at(5110.0)) == Catch::Approx(22.0));
    }
    SECTION("an offset far above the smallest: another printer, still counting forwards") {
        // Same local moment, a reactor clock 600 s behind but past the last eventtime.
        clock.observe(90050.0, at(5650.0));
        CHECK(*clock.reactor_now(at(5660.0)) == Catch::Approx(90060.0));
    }
    SECTION("reset forgets the offset") {
        clock.reset();
        CHECK_FALSE(clock.measured());
    }
}
