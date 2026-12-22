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

// A Klipper restart drops Klippy's process: Moonraker sends notify_klippy_disconnected,
// then notify_klippy_ready once it is back, and the client reruns discovery on ready.
// The fixture drains what the notifications queue for PrinterState after the mock is gone.
TEST_CASE_METHOD(
    HelixTestFixture,
    "MoonrakerClientMock restart reaches the client as Moonraker's klippy notifications",
    "[mock][restart]") {
    MoonrakerClientMock mock(MoonrakerClientMock::PrinterType::VORON_24, 100.0);

    std::mutex order_mutex;
    std::vector<std::string> order;
    std::atomic<int> connected{0};
    auto record = [&](const char* what) {
        std::lock_guard<std::mutex> lock(order_mutex);
        order.emplace_back(what);
    };
    mock.register_method_callback("notify_klippy_disconnected", "restart_test",
                                  [&](const json&) { record("disconnected"); });
    mock.register_method_callback("notify_klippy_ready", "restart_test",
                                  [&](const json&) { record("ready"); });
    mock.connect("ws://test", [&]() { connected.fetch_add(1); }, []() {});
    REQUIRE(connected.load() == 1);
    auto seen = [&]() {
        std::lock_guard<std::mutex> lock(order_mutex);
        return order;
    };
    auto wait_until = [](const std::function<bool()>& done, int timeout_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return true;
    };

    SECTION("a restart that comes back ready reruns discovery") {
        mock.gcode_script("FIRMWARE_RESTART");
        REQUIRE(wait_until([&]() { return connected.load() == 2; }, 2000));
        CHECK(seen() == std::vector<std::string>{"disconnected", "ready"});
    }

    SECTION("a restart that ends in a config error never announces ready") {
        mock.set_restart_outcome(MoonrakerClientMock::KlippyState::ERROR);
        mock.gcode_script("RESTART");
        REQUIRE(wait_until(
            [&]() { return mock.get_klippy_state() == MoonrakerClientMock::KlippyState::ERROR; },
            2000));
        CHECK(seen() == std::vector<std::string>{"disconnected"});
        CHECK(connected.load() == 1);
    }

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
