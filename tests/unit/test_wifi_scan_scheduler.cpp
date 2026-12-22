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

TEST_CASE("ScanScheduler backs off while the network count stays the same",
          "[wifi][scan_scheduler]") {
    ScanScheduler sched;
    REQUIRE(sched.should_trigger());
    REQUIRE_FALSE(sched.suppressed());
    REQUIRE(sched.next_interval_ms() == ScanScheduler::kBaseIntervalMs);

    // One scan at a time.
    sched.on_scan_started();
    REQUIRE_FALSE(sched.should_trigger());
    sched.on_scan_complete(5, false);
    REQUIRE(sched.should_trigger());
    REQUIRE(sched.next_interval_ms() == 10000); // nothing to compare against yet

    for (int interval : {20000, 30000, 30000}) {
        scan(sched, 5, false);
        CHECK(sched.next_interval_ms() == interval);
    }
    // Unchanged while disconnected never suppresses.
    CHECK_FALSE(sched.suppressed());
    CHECK(sched.should_trigger());
}

TEST_CASE("ScanScheduler pauses on a stable list while connected until the user or a drop",
          "[wifi][scan_scheduler]") {
    for (const bool user_refresh : {true, false}) {
        CAPTURE(user_refresh);
        ScanScheduler sched;
        scan(sched, 4, true);
        scan(sched, 4, true);
        CHECK_FALSE(sched.suppressed());
        CHECK(sched.should_trigger());
        scan(sched, 4, true); // second unchanged repeat
        REQUIRE(sched.suppressed());
        CHECK_FALSE(sched.should_trigger());
        CHECK(sched.next_interval_ms() == 30000);

        if (user_refresh) {
            sched.on_user_refresh();
        } else {
            sched.on_disconnected();
        }
        CHECK_FALSE(sched.suppressed());
        CHECK(sched.next_interval_ms() == ScanScheduler::kBaseIntervalMs);
        CHECK(sched.should_trigger());
    }
}

TEST_CASE("ScanScheduler resets the interval on a changed count without suppressing",
          "[wifi][scan_scheduler]") {
    ScanScheduler sched;

    // Baseline + one repeat to grow the interval, but not enough to suppress.
    sched.on_scan_started();
    sched.on_scan_complete(1, true);
    sched.on_scan_started();
    sched.on_scan_complete(1, true);
    REQUIRE(sched.next_interval_ms() == 20000);
    REQUIRE_FALSE(sched.suppressed());

    // A changed count resets the interval...
    sched.on_scan_started();
    sched.on_scan_complete(9, true);
    REQUIRE(sched.next_interval_ms() == ScanScheduler::kBaseIntervalMs);
    // ...and does not suppress.
    REQUIRE_FALSE(sched.suppressed());
    REQUIRE(sched.should_trigger());
}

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
