// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/async_lifetime_guard.h"
#include "../../include/config.h"
#include "../../include/core/http_executor.h"
#include "../../include/core/update_queue.h"
#include "../../include/wifi_backend.h"
#include "../../include/wifi_backend_mock.h"
#include "../../include/wifi_manager.h"
#include "../../include/wifi_radio_toggle.h"
#include "../ui_test_utils.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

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
