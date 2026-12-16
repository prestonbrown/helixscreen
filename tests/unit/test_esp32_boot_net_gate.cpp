// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/boot_net_gate.h.
//                 That is production firmware code; this gate only scans include/ and src/,
//                 so a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_boot_net_gate.cpp
 * @brief The K-Touch starts WiFi once the first UI frame has replaced the boot splash,
 *        and never waits longer than its cap for a frame that does not come.
 */

#include "firmware/helixscreen-esp32/components/helixapp/boot_net_gate.h"

#include "../catch_amalgamated.hpp"

namespace {
constexpr int64_t kArmed = 7'000'000; // the home panel came up 7 s after app start
} // namespace

TEST_CASE("WiFi waits while the splash is still on the panel", "[esp32][boot_net_gate]") {
    CHECK_FALSE(boot_net_may_start(false, kArmed, kArmed));
    CHECK_FALSE(boot_net_may_start(false, kArmed, kArmed + kBootNetMaxDeferUs - 1));
}

TEST_CASE("WiFi starts as soon as the first frame is shown", "[esp32][boot_net_gate]") {
    CHECK(boot_net_may_start(true, kArmed, kArmed));
    CHECK(boot_net_may_start(true, kArmed, kArmed + 700'000));
}

TEST_CASE("a frame that never comes holds WiFi back only up to the cap", "[esp32][boot_net_gate]") {
    CHECK(boot_net_may_start(false, kArmed, kArmed + kBootNetMaxDeferUs));
    CHECK(boot_net_may_start(false, kArmed, kArmed + 10 * kBootNetMaxDeferUs));
}
