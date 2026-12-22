// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for the boot-splash lifetime/status policy (include/splash_status.h).
// Pure logic — no LVGL, no fbdev, no filesystem.

#include "splash_status.h"

#include "catch_amalgamated.hpp"

using helix::splash::compose_splash_status;
using helix::splash::parse_meminfo_available_kb;
using helix::splash::sanitize_splash_message;
using helix::splash::splash_memory_ok;
using helix::splash::splash_should_continue;
using helix::splash::SplashLifetimePolicy;

TEST_CASE("splash lifetime: 30s without a heartbeat, the backstop with one", "[splash][lifetime]") {
    SplashLifetimePolicy p; // 30 / 180
    const long start = 1000;
    struct Row {
        long age;
        long beat; // seconds after start, -1: none ever seen
        bool keep;
    };
    const Row rows[] = {
        {0, -1, true},
        {29, -1, true},
        {30, -1, false},
        {45, 45, true},
        // Once a heartbeat was seen, a stale one still holds the splash: helix-screen
        // renders nothing until the splash exits, which takes ~20s after the last beat.
        {150, 56, true},
        {179, 179, true},
        {180, 180, false},
        {200, 56, false},
    };
    for (const Row& r : rows) {
        CAPTURE(r.age, r.beat);
        CHECK(splash_should_continue(p, start, start + r.age, r.beat < 0 ? -1 : start + r.beat) ==
              r.keep);
    }
}

TEST_CASE("parse_meminfo_available_kb extracts MemAvailable", "[splash][memory]") {
    REQUIRE(parse_meminfo_available_kb("MemTotal: 107264 kB\nMemAvailable:      34216 kB\n"
                                       "Buffers: 1024 kB\n") == 34216);
    REQUIRE(parse_meminfo_available_kb("MemAvailable:\t8192 kB\n") == 8192);
    // Absent field: -1, so no floor is enforced on an unknown value.
    REQUIRE(parse_meminfo_available_kb("MemTotal: 107264 kB\nMemFree: 4096 kB\n") == -1);
}

TEST_CASE("splash_memory_ok enforces the floor only when both values are known",
          "[splash][memory]") {
    REQUIRE(splash_memory_ok(1024, 0));  // floor disabled
    REQUIRE(splash_memory_ok(-1, 8192)); // unknown reading
    REQUIRE(splash_memory_ok(8192, 8192));
    REQUIRE_FALSE(splash_memory_ok(8191, 8192));
}

TEST_CASE("sanitize_splash_message trims and clamps", "[splash][status]") {
    REQUIRE(sanitize_splash_message("Starting Klipper… 40s\n") == "Starting Klipper… 40s");
    REQUIRE(sanitize_splash_message("  spaced  \t\n") == "  spaced");
    // Only the first line survives (mtime is the heartbeat, line 1 is the message).
    REQUIRE(sanitize_splash_message("line one\nline two\n") == "line one");
    REQUIRE(sanitize_splash_message("") == "");

    std::string long_msg(200, 'x');
    REQUIRE(sanitize_splash_message(long_msg).size() == 96);
}

TEST_CASE("compose_splash_status appends the splash-owned counter", "[splash][status]") {
    // Label + rising seconds: the splash owns the count so it keeps climbing
    // even after the gate hands off and stops writing the file.
    REQUIRE(compose_splash_status("Starting Klipper…", 0) == "Starting Klipper… 0s");
    REQUIRE(compose_splash_status("Starting Klipper…", 28) == "Starting Klipper… 28s");
    REQUIRE(compose_splash_status("Starting HelixScreen…", 45) == "Starting HelixScreen… 45s");

    // Empty label -> empty line (no bare counter before there's any status).
    REQUIRE(compose_splash_status("", 12) == "");

    // Negative elapsed is clamped to 0 (defensive; clock should never go back).
    REQUIRE(compose_splash_status("Starting Klipper…", -5) == "Starting Klipper… 0s");
}
