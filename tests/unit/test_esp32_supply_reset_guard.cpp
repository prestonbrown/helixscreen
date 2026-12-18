// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/supply_reset_guard.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_supply_reset_guard.cpp
 * @brief A run of supply resets caps the K-Touch backlight so the board stays up.
 */

#include "firmware/helixscreen-esp32/components/helixapp/supply_reset_guard.h"

#include "../catch_amalgamated.hpp"

using helix::esp::choose_supply_guard;
using helix::esp::ResetKind;

TEST_CASE("one supply reset counts but keeps full brightness", "[esp32][supply_guard]") {
    const auto choice = choose_supply_guard(ResetKind::SupplySag, 0);
    CHECK(choice.streak == 1);
    CHECK(choice.max_brightness_pct == 100);
    CHECK_FALSE(choice.warn);
}

TEST_CASE("a second supply reset in a row caps the backlight and warns", "[esp32][supply_guard]") {
    const auto choice = choose_supply_guard(ResetKind::SupplySag, 1);
    CHECK(choice.streak == 2);
    CHECK(choice.max_brightness_pct == 40);
    CHECK(choice.warn);
}

TEST_CASE("a power-on ends the streak and boots at full brightness", "[esp32][supply_guard]") {
    const auto choice = choose_supply_guard(ResetKind::PowerOn, 5);
    CHECK(choice.streak == 0);
    CHECK(choice.max_brightness_pct == 100);
    CHECK_FALSE(choice.warn);
}

TEST_CASE("a crash or deliberate restart leaves the streak and its cap as they are",
          "[esp32][supply_guard]") {
    for (ResetKind kind : {ResetKind::Crash, ResetKind::Other}) {
        const auto below = choose_supply_guard(kind, 1);
        CHECK(below.streak == 1);
        CHECK(below.max_brightness_pct == 100);
        CHECK_FALSE(below.warn);

        const auto capped = choose_supply_guard(kind, 3);
        CHECK(capped.streak == 3);
        CHECK(capped.max_brightness_pct == 40);
        CHECK(capped.warn);
    }
}

TEST_CASE("a capped session that stays up keeps its streak, so a restart after it stays capped",
          "[esp32][supply_guard]") {
    const auto session = choose_supply_guard(ResetKind::SupplySag, 1);
    REQUIRE(session.max_brightness_pct == 40);

    const int kept = helix::esp::supply_streak_after_healthy_minute(session);
    CHECK(kept == 2);
    const auto after_restart = choose_supply_guard(ResetKind::Other, kept);
    CHECK(after_restart.max_brightness_pct == 40);
    CHECK(after_restart.warn);
}

TEST_CASE("an uncapped session that stays up a minute ends the run", "[esp32][supply_guard]") {
    const auto session = choose_supply_guard(ResetKind::SupplySag, 0);
    REQUIRE(session.max_brightness_pct == 100);
    REQUIRE(session.streak == 1);

    const int kept = helix::esp::supply_streak_after_healthy_minute(session);
    CHECK(kept == 0);
    CHECK(choose_supply_guard(ResetKind::SupplySag, kept).max_brightness_pct == 100);
}

TEST_CASE("a boot with no streak to read caps after any supply reset", "[esp32][supply_guard]") {
    using helix::esp::supply_ceiling_without_streak;
    CHECK(supply_ceiling_without_streak(ResetKind::SupplySag) == 40);
    CHECK(supply_ceiling_without_streak(ResetKind::PowerOn) == 100);
    CHECK(supply_ceiling_without_streak(ResetKind::Crash) == 100);
    CHECK(supply_ceiling_without_streak(ResetKind::Other) == 100);
}
