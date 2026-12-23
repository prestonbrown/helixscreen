// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixnet/reconnect_backoff.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

#include "firmware/helixscreen-esp32/components/helixnet/reconnect_backoff.h"

#include "../catch_amalgamated.hpp"

using helix::next_backoff_delay_ms;

TEST_CASE("next_backoff_delay_ms doubles up to the cap", "[esp32][reconnect]") {
    REQUIRE(next_backoff_delay_ms(200, 2000) == 400);
    REQUIRE(next_backoff_delay_ms(400, 2000) == 800);
    REQUIRE(next_backoff_delay_ms(800, 2000) == 1600);
    // Doubling would overshoot the cap — clamp, don't overshoot.
    REQUIRE(next_backoff_delay_ms(1600, 2000) == 2000);
    // Already at (or past) the cap — stays put, never grows unbounded.
    REQUIRE(next_backoff_delay_ms(2000, 2000) == 2000);
    REQUIRE(next_backoff_delay_ms(3000, 2000) == 2000);
}
