// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/wifi_scan_scheduler.h"

#include "../catch_amalgamated.hpp"

using helix::wifi::ScanScheduler;

// ScanScheduler is a pure state machine — no LVGL, no timers, no backend —
// so these tests exercise it directly with no fixture needed.

namespace {

void scan(ScanScheduler& sched, int count, bool connected) {
    sched.on_scan_started();
    sched.on_scan_complete(count, connected);
}

} // namespace

// A failed trigger or fetch says nothing about whether the environment is stable: counting it
// as an unchanged result would stop scanning on a broken control socket.
TEST_CASE("ScanScheduler never backs off or suppresses on a failed scan",
          "[wifi][scan_scheduler]") {
    ScanScheduler sched;
    for (int i = 0; i < 10; ++i) {
        sched.on_scan_started();
        CHECK_FALSE(sched.should_trigger());
        sched.on_scan_failed();
        CHECK(sched.should_trigger());
        CHECK_FALSE(sched.suppressed());
    }
    CHECK(sched.next_interval_ms() == ScanScheduler::kBaseIntervalMs);

    // Failures between two unchanged results neither advance nor reset the streak.
    scan(sched, 4, true);
    scan(sched, 4, true);
    for (int i = 0; i < 3; ++i) {
        sched.on_scan_started();
        sched.on_scan_failed();
    }
    CHECK_FALSE(sched.suppressed());
    scan(sched, 4, true);
    CHECK(sched.suppressed());
}
