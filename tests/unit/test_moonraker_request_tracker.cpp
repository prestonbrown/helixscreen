// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/log_capture.h"
#include "../test_helpers/moonraker_request_tracker_test_access.h"
#include "hv/WebSocketClient.h"
#include "moonraker_request.h"
#include "moonraker_request_tracker.h"
#include "rpc_error_correlation.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// An exception escaping route_response() leaves libhv's onmessage handler and ends
// the process, which the watchdog answers with the recovery dialog (#931).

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

// check_timeouts() logs its pending count when the count, oldest method or level
// changes, and only past an age floor: every step of a healthy poll burst is a
// change, and those lines would fill a debug bundle's ring buffer.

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

namespace {

/// Capture harness passed as the emit_event lambda, records any events emitted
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
    req.intent = {silent, /*surfaces_errors=*/true}; // what a caller with an error_cb gets
    // Timestamp in the past, is_timed_out() compares elapsed vs timeout_ms.
    req.timestamp = std::chrono::steady_clock::now() - std::chrono::seconds(10);
    req.error_callback = [error_cb_fired](const MoonrakerError&) { error_cb_fired->store(true); };
    return req;
}

/// @param method also decides whether Klipper mirrors the failure as a `!!` line
///        (printer.gcode.script does; nothing else does), which the policy weighs
///        alongside @p intent, see helix::rpc_error_policy::RequestFacts.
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
    // A read whose caller takes the error is that caller's to report; a command is not.
    MoonrakerRequestTrackerTestAccess::inject_request(
        tracker, /*id=*/3,
        make_timed_out_request("server.files.get_directory", false, silent_fired));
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

    // Exactly one REQUEST_TIMEOUT event, from the loud one only
    int timeout_events = 0;
    for (const auto& r : capture.records) {
        if (r.type == MoonrakerEventType::REQUEST_TIMEOUT) {
            ++timeout_events;
            REQUIRE(r.details == "loud.op");
        }
    }
    REQUIRE(timeout_events == 1);
}

// Params holding invalid UTF-8 (a gcode script, filename or SSID) must
//        neither throw out of send() nor strand a pending request.

namespace {

// 0xC3 opens a two-byte sequence; 0x28 cannot continue it.
json invalid_utf8_params() {
    return json{{"script", std::string("M117 caf\xc3\x28")}};
}

} // namespace

TEST_CASE("send with invalid UTF-8 params does not throw or leak a pending request",
          "[moonraker][tracker][utf8]") {
    MoonrakerRequestTracker tracker;
    hv::WebSocketClient ws; // unconnected: send() reports failure

    bool error_cb_fired = false;
    RequestId id = 0;
    REQUIRE_NOTHROW(id = tracker.send(ws, "printer.gcode.script", invalid_utf8_params(), nullptr,
                                      [&](const MoonrakerError&) { error_cb_fired = true; }));
    REQUIRE(id == kInvalidRequestId);
    REQUIRE(error_cb_fired);
    REQUIRE(MoonrakerRequestTrackerTestAccess::pending_count(tracker) == 0);
}

TEST_CASE("fire-and-forget send with invalid UTF-8 params does not throw",
          "[moonraker][tracker][utf8]") {
    MoonrakerRequestTracker tracker;
    hv::WebSocketClient ws;

    int result = 0;
    REQUIRE_NOTHROW(
        result = tracker.send_fire_and_forget(ws, "printer.gcode.script", invalid_utf8_params()));
    REQUIRE(result < 0);
}
