// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// An exception escaping route_response() leaves libhv's onmessage handler and ends
// the process, which the watchdog answers with the recovery dialog (#931).

#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"

#include <stdexcept>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

TEST_CASE("route_response absorbs exceptions thrown from a user callback",
          "[moonraker][tracker][regression][crash-safety]") {
    MoonrakerRequestTracker tracker;
    int entered = 0;
    PendingRequest req;
    req.method = "test.method";
    req.timeout_ms = 60000;
    req.timestamp = std::chrono::steady_clock::now();
    json response = {{"jsonrpc", "2.0"}, {"id", 101}};

    SECTION("error_callback") {
        req.error_callback = [&entered](const MoonrakerError&) {
            ++entered;
            throw std::runtime_error("test exception from error_callback");
        };
        response["error"] = {{"code", -32600}, {"message", "test failure"}};
    }
    SECTION("success_callback") {
        req.success_callback = [&entered](const json&) {
            ++entered;
            throw std::runtime_error("test exception from success_callback");
        };
        response["result"] = json::object();
    }

    MoonrakerRequestTrackerTestAccess::inject_request(tracker, /*id=*/101, std::move(req));
    REQUIRE_NOTHROW(tracker.route_response(response, [](const MoonrakerEvent&) {}));
    REQUIRE(entered == 1);
}
