// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * WiFiManager's handling of a backend whose Wi-Fi join takes the link away
 * from a wired transport (a single-transport printer network daemon downs eth0
 * and moves the address to wlan0). The manager warns about the cost and sends
 * the join anyway, and the failure message a caller receives carries the
 * backend's own reason rather than a canned one.
 */

#include "../test_fixtures.h"
#include "../test_helpers/wifi_manager_test_access.h"
#include "../ui_test_utils.h"
#include "core/log_redact.h"
#include "wifi_backend.h"
#include "wifi_backend_mock.h"
#include "wifi_manager.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

// The result a caller receives is what classifies the failure — the manager
// must not leave every consumer sniffing the error string for a substring.

TEST_CASE_METHOD(LVGLTestFixture, "WiFiManager delivers a watchdog timeout as TIMEOUT",
                 "[1542][wifi][slow]") {
    auto backend = std::make_unique<WifiBackendMock>();
    REQUIRE(backend->start().success());
    auto manager = std::make_shared<helix::WiFiManager>(std::move(backend), /*silent=*/true);
    manager->init_self_reference(manager);

    int calls = 0;
    WiFiResult result = WiFiResult::SUCCESS;
    helix::WiFiManagerTestAccess::begin_connect(*manager,
                                                [&](bool, const std::string&, WiFiResult r) {
                                                    calls++;
                                                    result = r;
                                                });
    helix::WiFiManagerTestAccess::arm_connect_watchdog(*manager);

    lv_tick_inc(46000); // past kConnectTimeoutMs
    lv_timer_handler_safe();

    REQUIRE(calls == 1);
    REQUIRE(result == WiFiResult::TIMEOUT);
}
