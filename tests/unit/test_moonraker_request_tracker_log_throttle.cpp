// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// check_timeouts() logs its pending count when the count, oldest method or level
// changes, and only past an age floor: every step of a healthy poll burst is a
// change, and those lines would fill a debug bundle's ring buffer.

#include "../test_helpers/log_capture.h"
#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"

#include <chrono>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A request pending for `age`, with a timeout none of the ages reach
PendingRequest make_pending_request(const std::string& method, std::chrono::milliseconds age) {
    PendingRequest req;
    req.id = 0; // caller supplies the map key
    req.method = method;
    req.timeout_ms = 900000;
    req.intent.silent = false;
    req.timestamp = std::chrono::steady_clock::now() - age;
    return req;
}

/// check_timeouts() takes an emit_event sink; these tests assert on logs, not events.
auto ignore_events() {
    return [](const MoonrakerEvent&) {};
}

/// Matches only the periodic pending-count line, not the tracker's other
/// "[Request Tracker] ..." output (cancellations, timeouts).
constexpr const char* kPendingLine = "pending request(s); oldest";

} // namespace

TEST_CASE("check_timeouts reports the pending queue by the oldest request's age and method",
          "[moonraker][tracker][logging][regression][909]") {
    using std::chrono::milliseconds;
    constexpr uint32_t kFloorMs = MoonrakerRequestTracker::kPendingLogMinAgeMs;
    constexpr uint32_t kGcodeWarnMs = MoonrakerRequestTracker::kPendingWarnAgeGcodeMs;
    const struct {
        const char* name;
        const char* method;
        uint32_t age_ms;
        int lines; // for one state of the queue
        int warnings;
    } rows[] = {
        {"healthy poll burst", "server.spoolman.proxy", 50, 0, 0},
        {"past the age floor", "printer.objects.query", kFloorMs + 500, 1, 0},
        {"stuck (#909)", "printer.objects.query", 45000, 1, 1},
        // A script returns only when the macro does: an AFC change takes over a minute
        {"slow gcode script", "printer.gcode.script", 90000, 1, 0},
        {"stuck gcode script", "printer.gcode.script", kGcodeWarnMs + 1000, 1, 1},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        MoonrakerRequestTracker tracker;
        LogCapture logs;
        for (uint64_t id : {1, 2}) {
            MoonrakerRequestTrackerTestAccess::inject_request(
                tracker, id, make_pending_request(r.method, milliseconds(r.age_ms)));
        }

        // An unchanged queue is not reported again on the next tick
        tracker.check_timeouts(ignore_events());
        tracker.check_timeouts(ignore_events());
        CHECK(logs.count_containing(kPendingLine) == r.lines);
        CHECK(logs.count_containing("warning") == r.warnings);

        // A draining queue changes the count, which alone must not log a young one
        REQUIRE(tracker.cancel(2));
        tracker.check_timeouts(ignore_events());
        CHECK(logs.count_containing(kPendingLine) == 2 * r.lines);
    }
}
