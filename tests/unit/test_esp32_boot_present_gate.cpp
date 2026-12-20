// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/boot_present_gate.h.
//                 That is production firmware code; this gate only scans include/ and src/,
//                 so a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_boot_present_gate.cpp
 * @brief The K-Touch's first UI frame waits for WiFi's start to return, and never
 *        longer than its cap for a start that does not return.
 */

#include "firmware/helixscreen-esp32/components/helixapp/boot_present_gate.h"

#include "../catch_amalgamated.hpp"

namespace {
constexpr int64_t kReady = 7'700'000; // the first frame finished rendering 7.7 s after app start
constexpr int64_t kCap = BOOT_FIRST_PRESENT_MAX_HOLD_US;
} // namespace

TEST_CASE("the first frame waits while WiFi is still starting", "[esp32][boot_present_gate]") {
    CHECK_FALSE(boot_first_present_may_start(false, kReady, kReady, kCap));
    CHECK_FALSE(boot_first_present_may_start(false, kReady, kReady + kCap - 1, kCap));
}

TEST_CASE("the first frame is shown as soon as WiFi's start returns",
          "[esp32][boot_present_gate]") {
    CHECK(boot_first_present_may_start(true, kReady, kReady, kCap));
    CHECK(boot_first_present_may_start(true, kReady, kReady + 150'000, kCap));
}

TEST_CASE("a WiFi start that never returns holds the first frame only up to the cap",
          "[esp32][boot_present_gate]") {
    CHECK(boot_first_present_may_start(false, kReady, kReady + kCap, kCap));
    CHECK(boot_first_present_may_start(false, kReady, kReady + 10 * kCap, kCap));
}
