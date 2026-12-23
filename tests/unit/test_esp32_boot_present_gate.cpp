// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/boot_present_gate.h.
//                 That is production firmware code; this gate only scans include/ and src/,
//                 so a firmware/ include reads to it as no include at all.

// The K-Touch's first UI frame waits for WiFi's start to return, and never longer than its cap.

#include "firmware/helixscreen-esp32/components/helixapp/boot_present_gate.h"

#include "../catch_amalgamated.hpp"

namespace {
constexpr int64_t kReady = 7'700'000; // the first frame finished rendering 7.7 s after app start
constexpr int64_t kCap = BOOT_FIRST_PRESENT_MAX_HOLD_US;
} // namespace

TEST_CASE("the first frame waits for WiFi's start to return, up to the cap",
          "[esp32][boot_present_gate]") {
    struct Row {
        bool wifi_returned;
        int64_t after_ready_us;
        bool shows;
    };
    const Row rows[] = {
        {false, 0, false},        {false, kCap - 1, false}, {false, kCap, true},
        {false, 10 * kCap, true}, {true, 0, true},          {true, 150'000, true},
    };
    for (const Row& row : rows) {
        CAPTURE(row.wifi_returned, row.after_ready_us);
        CHECK(boot_first_present_may_start(row.wifi_returned, kReady, kReady + row.after_ready_us,
                                           kCap) == row.shows);
    }
}
