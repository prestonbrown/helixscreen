// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_request_tracker_silent.cpp
 * @brief Tests for MoonrakerRequestTracker::check_timeouts() silent-mode behavior.
 *
 * Context: exclude_object and other long-running RPCs opt into `silent=true` so the
 * global REQUEST_TIMEOUT event (which surfaces a user-facing toast) is suppressed when
 * the request eventually times out. The error callback still fires — the caller handles
 * its own error UX. Non-silent requests must retain the existing toast behavior.
 */

#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"
#include "rpc_error_correlation.h"

#include <atomic>
#include <thread>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

namespace {

/// Capture harness passed as the emit_event lambda — records any events emitted
/// during check_timeouts() so tests can assert on what (if anything) was surfaced.
struct EventCapture {
    struct Record {
        MoonrakerEventType type;
        std::string message;
        bool is_error;
        std::string details;
    };
    std::vector<Record> records;

    auto as_lambda() {
        return [this](const MoonrakerEvent& evt) {
            records.push_back({evt.type, evt.message, evt.is_error, evt.details});
        };
    }
};

/// Build a PendingRequest that is already timed out (timestamp in the past).
/// @param method RPC method name for the fake request
/// @param silent whether the request opted into silent mode
/// @param error_cb_fired out-param atomic set to true when the error callback is invoked
PendingRequest make_timed_out_request(const std::string& method, bool silent,
                                      std::shared_ptr<std::atomic<bool>> error_cb_fired) {
    PendingRequest req;
    req.id = 0; // caller supplies the map key
    req.method = method;
    req.timeout_ms = 1; // 1ms so is_timed_out() returns true immediately
    // Timeout suppression keys off intent.silent alone; surfaces_errors is
    // irrelevant to check_timeouts() and stays at its default.
    req.intent.silent = silent;
    // Timestamp in the past — is_timed_out() compares elapsed vs timeout_ms.
    req.timestamp = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    req.error_callback = [error_cb_fired](const MoonrakerError&) { error_cb_fired->store(true); };
    return req;
}

} // namespace

namespace {

/// @param method also decides whether Klipper mirrors the failure as a `!!` line
///        (printer.gcode.script does; nothing else does), which the policy weighs
///        alongside @p intent — see helix::rpc_error_policy::RequestFacts.
/// @param intent what the caller declared about who reports the error.
/// @param with_error_cb whether an error callback is actually installed. Kept
///        separate from @p intent so a test can pin that the DECLARED intent, not
///        the presence of a callback, is what drives the policy.
PendingRequest make_error_request(const std::string& method,
                                  helix::rpc_error_policy::CallerIntent intent, bool with_error_cb,
                                  std::shared_ptr<std::atomic<bool>> error_cb_fired) {
    PendingRequest req;
    req.method = method;
    req.intent = intent;
    req.timeout_ms = 100000;
    req.timestamp = std::chrono::steady_clock::now();
    if (with_error_cb) {
        req.error_callback = [error_cb_fired](const MoonrakerError&) {
            error_cb_fired->store(true);
        };
    }
    return req;
}

nlohmann::json make_error_response(uint64_t id, const std::string& message) {
    return nlohmann::json{{"id", id}, {"error", {{"code", -32000}, {"message", message}}}};
}

} // namespace

TEST_CASE("route_response decides who reports an RPC error", "[moonraker][tracker][dedup]") {
    // Recording the correlation mutes the `!!` broadcast for the same text, so it
    // is right only when the user has been or will be told some other way.
    const struct {
        const char* name;
        const char* method;
        bool silent;
        bool surfaces_errors;
        bool with_error_cb;
        const char* message;
        bool toast;
        bool recorded;
    } rows[] = {
        {"caller surfaces errors", "printer.gcode.script", false, true, true,
         "The value 'chamber' is not valid for HEATER", false, true},
        // An AMS macro send whose callback only logs: `!!` is all the user sees
        {"merely silent caller", "printer.gcode.script", true, false, true,
         "AFC_UNLOAD: lane not loaded", false, false},
        // No `!!` line follows this method, so the tracker's toast is the report
        {"unclaimed RPC error", "printer.objects.query", false, false, false, "Some failure", true,
         true},
        {"unclaimed gcode error", "printer.gcode.script", false, false, false,
         "Must home axis first", false, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        helix::rpc_error_correlation::clear_for_test();
        MoonrakerRequestTracker tracker;
        EventCapture capture;
        auto err_fired = std::make_shared<std::atomic<bool>>(false);
        MoonrakerRequestTrackerTestAccess::inject_request(
            tracker, /*id=*/100,
            make_error_request(r.method, {r.silent, r.surfaces_errors}, r.with_error_cb,
                               err_fired));

        tracker.route_response(make_error_response(100, r.message), capture.as_lambda(), nullptr);

        bool toast = false;
        for (const auto& record : capture.records) {
            toast = toast || record.type == MoonrakerEventType::RPC_ERROR;
        }
        CHECK(toast == r.toast);
        CHECK(err_fired->load() == r.with_error_cb);
        CHECK(helix::rpc_error_correlation::was_recently_handled(r.message) == r.recorded);
    }
}

TEST_CASE("check_timeouts handles a mix of silent and non-silent timeouts in one sweep",
          "[moonraker][tracker][regression]") {
    MoonrakerRequestTracker tracker;
    EventCapture capture;
    auto silent_fired = std::make_shared<std::atomic<bool>>(false);
    auto loud_fired = std::make_shared<std::atomic<bool>>(false);

    MoonrakerRequestTrackerTestAccess::inject_request(
        tracker,
        /*id=*/1, make_timed_out_request("silent.op", /*silent=*/true, silent_fired));
    // A handler may go back to the tracker: callbacks run outside its lock.
    PendingRequest loud = make_timed_out_request("loud.op", /*silent=*/false, loud_fired);
    loud.error_callback = [&tracker, loud_fired](const MoonrakerError&) {
        tracker.cancel(99);
        loud_fired->store(true);
    };
    MoonrakerRequestTrackerTestAccess::inject_request(tracker, /*id=*/2, std::move(loud));

    tracker.check_timeouts(capture.as_lambda());

    // Both error callbacks fire
    REQUIRE(silent_fired->load() == true);
    REQUIRE(loud_fired->load() == true);

    // Exactly one REQUEST_TIMEOUT event — from the loud one only
    int timeout_events = 0;
    for (const auto& r : capture.records) {
        if (r.type == MoonrakerEventType::REQUEST_TIMEOUT) {
            ++timeout_events;
            REQUIRE(r.details == "loud.op");
        }
    }
    REQUIRE(timeout_events == 1);
}
