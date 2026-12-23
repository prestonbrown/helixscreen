// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_invalid_sample_tracker.cpp
 * @brief Log-volume policy for permanently-rejected samples (#1348)
 *
 * Logging every sample TemperatureHistoryManager::add_sample_internal() rejects
 * is too much. The reject predicate is permanent for an open or unmounted
 * thermistor, so on a six-tool machine with no tools mounted that comes to
 * ~19 lines/sec forever: one field bundle was 95.5% this single message, which
 * evicted everything else from the 20,000-line crash ring and cut the bundle's
 * coverage to 16 minutes out of a 7.7 hour uptime.
 *
 * InvalidSampleTracker is the pure policy for it: report the two ends of
 * a run of rejections plus a heartbeat on a doubling interval in between, so
 * log volume is O(log uptime) instead of O(uptime) while a maintainer can still
 * see which key was bad, what it was reading, for how long, and how many samples
 * were dropped.
 *
 * No LVGL, no clock, no logging — the tracker is a pure function of the verdicts
 * and timestamps fed to it, so these tests pin the policy directly.
 */

#include "../../include/invalid_sample_tracker.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::InvalidSampleLog;
using helix::InvalidSampleReport;
using helix::InvalidSampleTracker;

namespace {

constexpr int64_t kOneSecondMs = 1000;
/// A thermistor reading -70°C, the shape reported in #1348 (min_temp: -100).
constexpr int kOpenThermistorDeci = -700;
constexpr int kSaneDeci = 2050;

/// Feed @p count invalid samples at 1 Hz starting at @p start_ms, collecting
/// every loggable report along with the offset at which it fired.
struct Emission {
    int64_t at_ms;
    InvalidSampleReport report;
};

std::vector<Emission> feed_invalid(InvalidSampleTracker& tracker, const std::string& key,
                                   int64_t count, int64_t start_ms = 0) {
    std::vector<Emission> out;
    for (int64_t i = 0; i < count; ++i) {
        const int64_t t = start_ms + i * kOneSecondMs;
        const InvalidSampleReport r = tracker.record(key, false, kOpenThermistorDeci, t);
        if (r.loggable()) {
            out.push_back({t, r});
        }
    }
    return out;
}

} // namespace

TEST_CASE("InvalidSampleTracker reports both ends of each key's runs", "[1348][logging]") {
    InvalidSampleTracker tracker;
    CHECK_FALSE(tracker.record("healthy", true, kSaneDeci, 0).loggable());
    CHECK(tracker.log_events() == 0);
    CHECK_FALSE(tracker.in_run("healthy"));

    const InvalidSampleReport first = tracker.record("heater_bed", false, -640, 5000);
    CHECK(first.what == InvalidSampleLog::Entered);
    CHECK(first.first_temp_deci == -640);
    CHECK_FALSE(tracker.record("heater_bed", false, -641, 6000).loggable());

    feed_invalid(tracker, "extruder2", 300);
    const int64_t events = tracker.log_events();
    const InvalidSampleReport recovered =
        tracker.record("extruder2", true, kSaneDeci, 300 * kOneSecondMs);
    REQUIRE(recovered.what == InvalidSampleLog::Recovered);
    CHECK(recovered.dropped == 300);
    CHECK(recovered.duration_ms == 300 * kOneSecondMs);
    CHECK(recovered.first_temp_deci == kOpenThermistorDeci);
    CHECK(recovered.last_temp_deci == kOpenThermistorDeci);
    CHECK(tracker.log_events() == events + 1);

    // Recovery closes only its own key's run, and healthy samples stay silent.
    CHECK_FALSE(tracker.in_run("extruder2"));
    CHECK(tracker.dropped_in_run("extruder2") == 0);
    CHECK_FALSE(tracker.record("extruder2", true, kSaneDeci, 301 * kOneSecondMs).loggable());
    CHECK(tracker.in_run("heater_bed"));
    CHECK(tracker.dropped_in_run("heater_bed") == 2);

    // A second bad run announces itself at once, not after the last run's backoff window.
    const InvalidSampleReport again = tracker.record("extruder2", false, -900, 302 * kOneSecondMs);
    CHECK(again.what == InvalidSampleLog::Entered);
    CHECK(again.dropped == 1);
    CHECK(again.first_temp_deci == -900);
    CHECK(again.duration_ms == 0);

    // The wall clock stepping backwards mid-run reads as zero age.
    const InvalidSampleReport stepped = tracker.record("extruder2", true, kSaneDeci, 0);
    REQUIRE(stepped.what == InvalidSampleLog::Recovered);
    CHECK(stepped.duration_ms == 0);
}
