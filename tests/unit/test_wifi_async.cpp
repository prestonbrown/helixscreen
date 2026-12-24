// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/config.h"
#include "../../include/core/update_queue.h"
#include "../../include/wifi_backend.h"
#include "../../include/wifi_radio_toggle.h"
#include "../../include/wifi_scan_scheduler.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "async_lifetime_guard.h"
#include "core/http_executor.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::WiFiManager;
using helix::WiFiManagerTestAccess;
using helix::http::HttpExecutor;
using namespace helix;
using helix::wifi::ScanScheduler;

namespace {

struct StatusAsyncFixture : LVGLTestFixture {
    WifiBackendMock* mock = nullptr;
    std::shared_ptr<WiFiManager> wm;
    helix::AsyncLifetimeGuard guard;

    StatusAsyncFixture() {
        auto backend = std::make_unique<WifiBackendMock>();
        mock = backend.get();
        wm = std::make_shared<WiFiManager>(std::move(backend));
        wm->init_self_reference(wm);
        HttpExecutor::fast().start();
    }

    ~StatusAsyncFixture() override {
        // Never leave a worker parked in a held read, or the pool stopped for
        // the next test.
        mock->release_held_status();
        HttpExecutor::fast().start();
    }
};

void scan(ScanScheduler& sched, int count, bool connected) {
    sched.on_scan_started();
    sched.on_scan_complete(count, connected);
}

} // namespace

// WiFiManager::get_status_async(): the non-blocking status read UI callers use
// instead of a wpa_supplicant round trip on the LVGL thread.

TEST_CASE_METHOD(StatusAsyncFixture, "get_status_async answers inline when the pool is not running",
                 "[wifi][wifi_status_async]") {
    // ESP32 never starts the pool, and submit() on a pool that is not running
    // drops the work, so the answer would otherwise never come.
    HttpExecutor::fast().stop();
    mock->set_connected_state(true, "InlineNet", "192.168.1.100", 75);

    std::string ssid;
    wm->get_status_async(guard.token(),
                         [&](const WifiBackend::ConnectionStatus& s) { ssid = s.ssid; });

    CHECK(ssid == "InlineNet");
    CHECK(WiFiManagerTestAccess::radio_ops_inflight(*wm) == 0);
}

TEST_CASE_METHOD(StatusAsyncFixture,
                 "a status read the executor drops unrun releases its op and its waiters",
                 "[wifi][wifi_status_async]") {
    auto& fast = HttpExecutor::fast();
    std::promise<void> gate;
    std::shared_future<void> open = gate.get_future().share();
    std::atomic<int> parked{0};
    for (int i = 0; i < 4; ++i) {
        fast.submit([open, &parked]() {
            parked++;
            open.wait();
        });
    }
    REQUIRE(wait_until([&]() { return parked.load() == 4; }));

    bool dropped_answered = false;
    wm->get_status_async(guard.token(),
                         [&](const WifiBackend::ConnectionStatus&) { dropped_answered = true; });
    CHECK(WiFiManagerTestAccess::radio_ops_inflight(*wm) == 1);

    // Every worker is parked, so the read is still queued: stop() drops it unrun.
    fast.stop(std::chrono::milliseconds(20));
    gate.set_value();
    CHECK(WiFiManagerTestAccess::radio_ops_inflight(*wm) == 0);
    CHECK_FALSE(dropped_answered);

    // The next caller starts a fresh read that also answers the stranded waiter.
    fast.start();
    bool next_answered = false;
    wm->get_status_async(guard.token(),
                         [&](const WifiBackend::ConnectionStatus&) { next_answered = true; });
    REQUIRE(wait_until([&]() { return dropped_answered && next_answered; }));
    CHECK(WiFiManagerTestAccess::radio_ops_inflight(*wm) == 0);
}

// nmcli radio-state parsing (drives WifiBackendNetworkManager::is_radio_enabled)

TEST_CASE("wifi_parse_nm_radio_state reads nmcli's answer and never guesses", "[wifi][nm][radio]") {
    struct Row {
        const char* reply;
        std::optional<bool> expected;
    };
    // Unknown must never read as "enabled": guessing that snaps the switch back on.
    const Row rows[] = {
        {"enabled\n", true},
        {"disabled\n", false},
        {"  enabled  \n", true}, // non-terse nmcli pads the value
        {"DISABLED", false},
        {"", std::nullopt},
        {"   \n\t ", std::nullopt},
        {"missing", std::nullopt},
        {"Error: NetworkManager is not running.", std::nullopt},
    };
    for (const auto& row : rows) {
        CAPTURE(row.reply);
        CHECK(wifi_parse_nm_radio_state(row.reply) == row.expected);
    }
}

TEST_CASE("wifi_parse_nm_device_state reads GENERAL.STATE", "[wifi][nm][wifi_dhcp_pending]") {
    // 70 (DHCP pending) through 100 count as joined, so a poll landing in 80
    // or 90 on the way up does not read as a drop.
    const auto [value, connected, getting_ipv4] = GENERATE(table<const char*, bool, bool>({
        {"100 (connected)", true, false},
        {"70 (connecting (getting IP configuration))", true, true},
        {"80 (connecting (checking IP connectivity))", true, false},
        {"90 (connecting (starting secondary connections))", true, false},
        {"50 (connecting (configuring))", false, false},
        {"110 (deactivating)", false, false},
        {"30 (disconnected)", false, false},
        {"", false, false},
    }));
    const auto state = helix::wifi::wifi_parse_nm_device_state(value);
    CHECK(state.connected == connected);
    CHECK(state.getting_ipv4 == getting_ipv4);
}

// ScanScheduler is a pure state machine — no LVGL, no timers, no backend —
// so these tests exercise it directly with no fixture needed.

// A failed trigger or fetch says nothing about whether the environment is stable: counting it
// as an unchanged result would stop scanning on a broken control socket.
TEST_CASE("ScanScheduler never backs off or suppresses on a failed scan",
          "[wifi][scan_scheduler]") {
    ScanScheduler sched;
    for (int i = 0; i < 10; ++i) {
        sched.on_scan_started();
        CHECK_FALSE(sched.should_trigger());
        sched.on_scan_failed();
        CHECK(sched.should_trigger());
        CHECK_FALSE(sched.suppressed());
    }
    CHECK(sched.next_interval_ms() == ScanScheduler::kBaseIntervalMs);

    // Failures between two unchanged results neither advance nor reset the streak.
    scan(sched, 4, true);
    scan(sched, 4, true);
    for (int i = 0; i < 3; ++i) {
        sched.on_scan_started();
        sched.on_scan_failed();
    }
    CHECK_FALSE(sched.suppressed());
    scan(sched, 4, true);
    CHECK(sched.suppressed());
}
