// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../counting_worker_stub.h"
#include "../helix_test_fixture.h"
#include "bundle_console_command.h"
#include "moonraker_client_mock.h"
#include "netd_test_server.h"
#include "system/bundle_send_limiter.h"
#include "system/debug_bundle_collector.h"

#include <fstream>
#include <iterator>
#include <mutex>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using Verdict = BundleSendLimiter::Verdict;

TEST_CASE("bundle console: only Klipper's whole answer counts as a request",
          "[debug-bundle][bundle_console]") {
    using bundle_console::is_request;
    CHECK(is_request("// Unknown command:\"HELIX_DEBUG_BUNDLE\""));
    CHECK(is_request("// ECHO HELIX_DEBUG_BUNDLE=1"));
    CHECK(is_request("// {\"code\":\"key61, \"msg\":\"Unknown command:HELIX_DEBUG_BUNDLE\", "
                     "\"values\": [\"HELIX_DEBUG_BUNDLE\"]}"));
    std::ifstream cfg("assets/config/helix_macros.cfg");
    const std::string macros{std::istreambuf_iterator<char>(cfg), {}};
    CHECK(macros.find("\"" + std::string(bundle_console::kMacroLine.substr(3)) + "\"") !=
          std::string::npos);

    CHECK_FALSE(is_request("HELIX_DEBUG_BUNDLE"));
    CHECK_FALSE(is_request("echo: // Unknown command:\"HELIX_DEBUG_BUNDLE\""));
    CHECK_FALSE(is_request("// Unknown command:\"HELIX_DEBUG_BUNDLE\" again"));
    CHECK_FALSE(is_request("// Unknown command:\"HELIX_DEBUG_BUNDLES\""));
    // Its own answers must not ask again.
    CHECK_FALSE(is_request("// HelixScreen: Making a debug bundle."));
}

TEST_CASE("bundle console: a server's text cannot become a second G-code",
          "[debug-bundle][bundle_console]") {
    for (const bool respond : {true, false}) {
        const std::string gcode = bundle_console::reply_gcode("A1\nM112\n\";G28\\", respond);
        CHECK(gcode.find_first_of("\n;\\") == std::string::npos);
        CHECK(gcode.substr(gcode.size() - 10) == "A1M112G28\"");
    }
}

TEST_CASE("bundle send limiter: one at a time, then a pause", "[debug-bundle][bundle_console]") {
    BundleSendLimiter limiter;
    const auto first = limiter.begin(1000);
    REQUIRE(first.verdict == Verdict::Go);
    CHECK(limiter.begin(1001).verdict == Verdict::Busy);
    limiter.end(first.ticket, true, "CODE", 1010);
    const auto refused = limiter.begin(1189);
    CHECK(refused.verdict == Verdict::Cooldown);
    CHECK(refused.wait_s == 1);
    CHECK(refused.last_code == "CODE");
    const auto stuck = limiter.begin(1190);
    REQUIRE(stuck.verdict == Verdict::Go);
    // A send that never came back does not block the next, and cannot end it late.
    const auto next = limiter.begin(1190 + BundleSendLimiter::kStuckAfterS);
    REQUIRE(next.verdict == Verdict::Go);
    limiter.end(stuck.ticket, true, "LATE", 1800);
    CHECK(limiter.begin(1801).verdict == Verdict::Busy);
}

TEST_CASE_METHOD(HelixTestFixture, "bundle console: a frozen UI thread still gets a share code",
                 "[debug-bundle][bundle_console][slow]") {
    // This thread is the UI thread, and it never drains its queue.
    helix_test::CountingWorkerStub server{"{\"share_code\":\"TESTCODE\"}"};
    helix_test::EnvVarGuard url{"HELIX_BUNDLE_WORKER_URL"};
    helix_test::EnvVarGuard opt_in{"HELIX_DIAGNOSTIC_UPLOADS"};
    url.set(server.url());
    opt_in.set("1");
    BundleSendLimiter::instance().reset_for_test();
    std::mutex mutex;
    std::string console;
    BundleOptions seen;
    DebugBundleCollector::set_collect_override_for_test([&](const BundleOptions& options) {
        std::lock_guard<std::mutex> lock(mutex);
        seen = options;
        return nlohmann::json::object();
    });
    MoonrakerClientMock client;
    client.register_method_callback("notify_gcode_response", "test",
                                    [&](const nlohmann::json& msg) {
                                        std::lock_guard<std::mutex> lock(mutex);
                                        console += msg["params"][0].get<std::string>() + "\n";
                                    });
    const auto printed = [&](const char* text) {
        return helix_test::wait_until([&] {
            std::lock_guard<std::mutex> lock(mutex);
            return console.find(text) != std::string::npos;
        });
    };
    BundleConsoleCommand command(&client);

    client.gcode_script("HELIX_DEBUG_BUNDLE");
    CHECK(printed("// HelixScreen: Debug bundle sent. Share code: TESTCODE\n"));
    CHECK(seen.ui_unavailable.find("screen frozen for") == 0);
    CHECK(seen.printer.print_active);

    client.gcode_script("HELIX_DEBUG_BUNDLE");
    CHECK(printed("// HelixScreen: A debug bundle was sent moments ago. Share code: TESTCODE."));
    CHECK(server.request_count() == 1);
    DebugBundleCollector::set_collect_override_for_test(nullptr);
    BundleSendLimiter::instance().reset_for_test();
}
