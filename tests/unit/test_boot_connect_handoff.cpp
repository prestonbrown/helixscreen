// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The boot's first Moonraker connect waits for WiFi AND for the boot thread to
// have exited, plus one poll for its stack to be freed, and starts exactly once.

#include "boot_connect_handoff.h"

#include "../catch_amalgamated.hpp"

using helix::BootConnectHandoff;
using Step = BootConnectHandoff::Step;

TEST_CASE("BootConnectHandoff waits for WiFi and the thread's exit, then connects once",
          "[boot_connect_handoff]") {
    const bool wifi_first = GENERATE(true, false);
    CAPTURE(wifi_first);
    BootConnectHandoff h;
    if (wifi_first) {
        h.wifi_up();
    } else {
        h.thread_exited();
    }
    for (int i = 0; i < 5; ++i) {
        REQUIRE(h.poll() == Step::Wait);
    }
    if (wifi_first) {
        h.thread_exited();
    } else {
        h.wifi_up();
    }
    REQUIRE(h.poll() == Step::Wait); // the stack is freed after the thread returns
    REQUIRE(h.poll() == Step::Connect);
    for (int i = 0; i < 5; ++i) {
        REQUIRE(h.poll() == Step::Done);
    }
}
