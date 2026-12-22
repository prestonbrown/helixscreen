// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/pid_progress_tracker.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("PidProgressTracker: heating, measured ETA, held at 95 until complete",
          "[pid_progress]") {
    PidProgressTracker tracker;
    tracker.start(PidProgressTracker::Heater::EXTRUDER, 200, 25.0f);
    tracker.on_temperature(50.0f, 1000);
    CHECK(tracker.phase() == PidProgressTracker::Phase::HEATING);
    CHECK(tracker.progress_percent() > 0);
    CHECK(tracker.progress_percent() < 95);
    tracker.on_temperature(210.0f, 30000); // overshoot is still heating
    CHECK(tracker.phase() == PidProgressTracker::Phase::HEATING);
    tracker.on_temperature(195.0f, 45000); // back under target
    CHECK(tracker.phase() == PidProgressTracker::Phase::OSCILLATING);

    tracker.on_temperature(205.0f, 60000);
    tracker.on_temperature(195.0f, 75000);
    const auto eta = tracker.eta_seconds(); // 3 cycles left at 30 s each
    REQUIRE(eta.has_value());
    CHECK(*eta >= 80);
    CHECK(*eta <= 100);

    for (uint32_t t = 90000; t < 250000; t += 30000) {
        tracker.on_temperature(205.0f, t);
        tracker.on_temperature(195.0f, t + 15000);
    }
    CHECK(tracker.progress_percent() == 95);
    tracker.mark_complete();
    CHECK(tracker.progress_percent() == 100);
}

TEST_CASE("PidProgressTracker with history provides immediate ETA", "[pid_progress]") {
    PidProgressTracker tracker;
    tracker.set_history(2.0f, 300.0f); // 2 s per degree, 300 s of oscillation
    tracker.start(PidProgressTracker::Heater::BED, 100, 25.0f);

    const auto eta = tracker.eta_seconds(); // 75 * 2 + 300
    REQUIRE(eta.has_value());
    CHECK(*eta >= 440);
    CHECK(*eta <= 460);
}

TEST_CASE("PidProgressTracker measured values for persistence", "[pid_progress]") {
    PidProgressTracker tracker;
    tracker.start(PidProgressTracker::Heater::BED, 100, 25.0f);

    // Simulate heating: establish start tick, then 75 degrees in 150 seconds = 2.0 s/°C
    tracker.on_temperature(25.0f, 1000);    // establishes start_tick_ = 1000
    tracker.on_temperature(100.0f, 151000); // 75°C in 150s → 2.0 s/°C
    REQUIRE(tracker.measured_heat_rate() > 1.9f);
    REQUIRE(tracker.measured_heat_rate() < 2.1f);

    // Enter oscillation phase
    tracker.on_temperature(105.0f, 160000); // overshoot
    tracker.on_temperature(95.0f, 180000);  // first downward crossing

    // 4 more cycles, 60 seconds each
    uint32_t t = 180000;
    for (int i = 0; i < 4; i++) {
        t += 30000;
        tracker.on_temperature(105.0f, t);
        t += 30000;
        tracker.on_temperature(95.0f, t);
    }

    // 5 oscillations total, 4 measured intervals of 60s each = 240s total
    float osc_duration = tracker.measured_oscillation_duration();
    REQUIRE(osc_duration > 230.0f);
    REQUIRE(osc_duration < 250.0f);
}
