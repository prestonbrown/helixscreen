// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_mock_behavior.cpp
 * @brief MoonrakerClientMock behaviors other tests and --test runs rely on
 */

#include "../../include/app_globals.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../include/runtime_config.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("MoonrakerAPI never derives an HTTP base URL from a mock connection",
          "[connection][slow][url]") {
    // Guards the reason the mock did not record its URL for so long: deriving an
    // HTTP base from it would aim real file transfers at the operator's actual
    // printer from a --test run that is supposed to touch nothing.
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24);
    mock.connect("ws://192.168.1.67:7125/websocket", []() {}, []() {});

    // RAII, not a restore at the end of the body: a failing SECTION would skip
    // a trailing restore and leak test_mode into every test that runs after.
    ScopedRuntimeConfig scoped_config;
    get_runtime_config()->test_mode = true;
    get_runtime_config()->use_real_moonraker = false;

    REQUIRE(get_runtime_config()->should_mock_moonraker());

    MoonrakerAPI api(mock, get_printer_state());

    SECTION("derivation is refused while Moonraker is mocked") {
        CHECK(api.get_http_base_url().empty());
        CHECK_FALSE(api.ensure_http_base_url());
        CHECK(api.get_http_base_url().empty());
    }

    SECTION("an explicitly configured base URL still wins") {
        api.set_http_base_url("http://configured.example:7125");
        CHECK(api.ensure_http_base_url());
        CHECK(api.get_http_base_url() == "http://configured.example:7125");
    }

    mock.stop_temperature_simulation();
    mock.disconnect();
}

// The rediscovery a restart's notify_klippy_ready starts runs on the mock's restart
// thread, as the real client's runs on its socket thread, while the app keeps
// sending from its own. A TSan run of this case reports any send bookkeeping the
// two share unguarded.
TEST_CASE_METHOD(HelixTestFixture, "MoonrakerClientMock rediscovery sends beside the caller's",
                 "[mock][restart]") {
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24, 100.0);
    std::atomic<int> discovered{0};
    mock.connect(
        "ws://test", [&]() { mock.discover_printer([&]() { discovered.fetch_add(1); }); }, []() {});
    REQUIRE(discovered.load() == 1);

    mock.gcode_script("FIRMWARE_RESTART");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    int sends = 0;
    bool recorded = true;
    while (discovered.load() < 2 && std::chrono::steady_clock::now() < deadline) {
        mock.send_jsonrpc(
            "printer.gcode.script", json{{"script", "M115"}}, [](const json&) {},
            [](const MoonrakerError&) {}, 0, /*silent=*/true);
        recorded = recorded && !mock.last_send_method().empty();
        ++sends;
    }
    CHECK(discovered.load() == 2);
    CHECK(sends > 0);
    CHECK(recorded);
    mock.disconnect();
}
