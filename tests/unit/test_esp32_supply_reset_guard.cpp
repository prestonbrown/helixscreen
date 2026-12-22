// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/supply_reset_guard.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

#include "firmware/helixscreen-esp32/components/helixapp/supply_reset_guard.h"

#include "../catch_amalgamated.hpp"

using helix::esp::choose_supply_guard;
using helix::esp::ResetKind;

TEST_CASE("supply resets in a row cap the backlight", "[esp32][supply_guard]") {
    struct Row {
        const char* name;
        ResetKind reset;
        int streak_in;
        int streak;
        int ceiling;
        bool warn;
    };
    const Row rows[] = {
        {"first supply reset", ResetKind::SupplySag, 0, 1, 100, false},
        {"second in a row", ResetKind::SupplySag, 1, 2, 40, true},
        {"power-on ends the run", ResetKind::PowerOn, 5, 0, 100, false},
        // A crash or deliberate restart leaves the run and its cap as they are.
        {"crash below the cap", ResetKind::Crash, 1, 1, 100, false},
        {"crash while capped", ResetKind::Crash, 3, 3, 40, true},
        {"restart below the cap", ResetKind::Other, 1, 1, 100, false},
        {"restart while capped", ResetKind::Other, 3, 3, 40, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto choice = choose_supply_guard(row.reset, row.streak_in);
        CHECK(choice.streak == row.streak);
        CHECK(choice.max_brightness_pct == row.ceiling);
        CHECK(choice.warn == row.warn);
    }

    // With no streak to read, any supply reset caps.
    using helix::esp::supply_ceiling_without_streak;
    CHECK(supply_ceiling_without_streak(ResetKind::SupplySag) == 40);
    CHECK(supply_ceiling_without_streak(ResetKind::PowerOn) == 100);
    CHECK(supply_ceiling_without_streak(ResetKind::Crash) == 100);
    CHECK(supply_ceiling_without_streak(ResetKind::Other) == 100);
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
