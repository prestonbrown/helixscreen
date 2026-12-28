// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../counting_worker_stub.h"
#include "../helix_test_fixture.h"
#include "bundle_console_command.h"
#include "moonraker_client_mock.h"
#include "netd_test_server.h"
#include "system/bundle_send_limiter.h"
#include "system/debug_bundle_collector.h"

#include <mutex>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

TEST_CASE("bundle console: only Klipper's whole answer counts as a request",
          "[debug-bundle][bundle_console]") {
    using bundle_console::is_request;
    CHECK(is_request("// Unknown command:\"HELIX_DEBUG_BUNDLE\""));
    CHECK(is_request("// ECHO HELIX_DEBUG_BUNDLE=1"));
    CHECK_FALSE(is_request("echo: // Unknown command:\"HELIX_DEBUG_BUNDLE\""));
    CHECK_FALSE(is_request("// Unknown command:\"HELIX_DEBUG_BUNDLE\" again"));
    // Whatever a server answers, the reply stays one G-code.
    CHECK(bundle_console::reply_gcode("A\nM112\n\";G28\\", false) ==
          "ECHO HELIXSCREEN=\"AM112G28\"");
}

TEST_CASE("bundle console: a line of a print file is not a request",
          "[debug-bundle][bundle_console]") {
    using nlohmann::json;
    const json typed = {{"type", "command"}, {"message", "helix_debug_bundle\n"}};
    const json answer = {{"type", "response"},
                         {"message", "// Unknown command:\"HELIX_DEBUG_BUNDLE\""}};
    const auto was_typed = [](json entries) {
        return bundle_console::was_typed({{"gcode_store", std::move(entries)}});
    };
    CHECK(was_typed({typed, answer}));
    CHECK_FALSE(was_typed(json::array({answer})));
    CHECK_FALSE(was_typed({typed, answer, answer}));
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
    DebugBundleCollector::set_collect_override_for_test(
        [](const BundleOptions&) { return nlohmann::json::object(); });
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
    client.gcode_script("HELIX_DEBUG_BUNDLE");
    CHECK(printed("// HelixScreen: A debug bundle was sent moments ago. Share code: TESTCODE."));
    CHECK(server.request_count() == 1);
    DebugBundleCollector::set_collect_override_for_test(nullptr);
    BundleSendLimiter::instance().reset_for_test();
}
