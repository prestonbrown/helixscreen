// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/main/backlight_ramp.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_backlight_ramp.cpp
 * @brief The K-Touch backlight lights from off in steps, and any newer level wins over a
 *        ramp still running.
 */

#include "firmware/helixscreen-esp32/main/backlight_ramp.h"

#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

// Ticks until the ramp reports nothing more to write, collecting each duty it writes.
std::vector<uint32_t> run_ticks(backlight_ramp& r) {
    std::vector<uint32_t> written;
    uint32_t duty = 0;
    for (unsigned i = 0; i < 2 * BACKLIGHT_RAMP_STEPS && backlight_ramp_tick(&r, &duty); ++i) {
        written.push_back(duty);
    }
    return written;
}

} // namespace

// A quarter of the 11-bit range, as board_display.c passes.
constexpr uint32_t kMinRise = 511;

TEST_CASE("lighting the backlight from off ramps up in steps to the level", "[esp32][backlight]") {
    backlight_ramp r{};
    const uint32_t first = backlight_ramp_set(&r, 1637, kMinRise);
    REQUIRE(r.ramping);
    CHECK(first == 164);

    const std::vector<uint32_t> steps = run_ticks(r);
    REQUIRE(steps.size() == BACKLIGHT_RAMP_STEPS - 1);
    CHECK(steps.front() == 328);
    CHECK(steps.back() == 1637);
    CHECK_FALSE(r.ramping);
}

TEST_CASE("waking from a dim level near off ramps up from that level", "[esp32][backlight]") {
    backlight_ramp r{};
    backlight_ramp_set(&r, 20, kMinRise); // a 1% dim: a rise too small to ramp
    REQUIRE_FALSE(r.ramping);

    const uint32_t first = backlight_ramp_set(&r, 1637, kMinRise);
    REQUIRE(r.ramping);
    CHECK(first == 182);
    CHECK(run_ticks(r).back() == 1637);
}

TEST_CASE("a small rise and any fall are written at once", "[esp32][backlight]") {
    backlight_ramp r{};
    backlight_ramp_set(&r, 1637, kMinRise);
    run_ticks(r);
    REQUIRE(r.duty == 1637);

    CHECK(backlight_ramp_set(&r, 614, kMinRise) == 614);
    CHECK_FALSE(r.ramping);
    CHECK(backlight_ramp_set(&r, 1125, kMinRise) == 1125);
    CHECK_FALSE(r.ramping);
}

TEST_CASE("a level set mid-ramp is written at once and no later tick overwrites it",
          "[esp32][backlight]") {
    backlight_ramp r{};
    backlight_ramp_set(&r, 2047, kMinRise);
    uint32_t duty = 0;
    REQUIRE(backlight_ramp_tick(&r, &duty));

    // A dim, then a sleep, landing while the panel is still lighting.
    CHECK(backlight_ramp_set(&r, 614, kMinRise) == 614);
    CHECK(run_ticks(r).empty());
    CHECK(backlight_ramp_set(&r, 0, kMinRise) == 0);
    CHECK(run_ticks(r).empty());
    CHECK(r.duty == 0);
}
