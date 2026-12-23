// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What a klipper-toolchanger backend refuses from the clickable toolhead.

#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_toolchanger.h"
#include "ams_types.h"

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using helix::AmsResult;
using helix::test::ToolChangerHelper;

TEST_CASE("A tool changer refuses what it cannot do and sends nothing",
          "[ams][toolchanger][toolchanger_actions]") {
    auto refused = [](const helix::AmsError& error, AmsResult why) {
        CHECK_FALSE(error);
        CHECK(error.result == why);
    };
    ToolChangerHelper tc(4);
    tc.feed_status("ready", 0);

    // No feed, so Load and Unload never mount or park.
    const auto load = tc.load_filament(1);
    refused(load, AmsResult::NOT_SUPPORTED);
    CHECK_FALSE(load.user_msg.empty());
    refused(tc.unload_filament(0), AmsResult::NOT_SUPPORTED);
    for (int tool : {-1, 4, 99}) {
        CAPTURE(tool);
        refused(tc.change_tool(tool), AmsResult::INVALID_SLOT);
    }
    CHECK(tc.sent().empty());
    CHECK(tc.get_current_action() == AmsAction::IDLE);
    CHECK(tc.get_current_slot() == 0);
    CHECK(tc.head_filament_ops(0).load == helix::FilamentOpSupport::Manual);

    // An unacknowledged swap is still running.
    REQUIRE(tc.change_tool(1));
    REQUIRE(tc.get_current_action() != AmsAction::IDLE);
    refused(tc.change_tool(2), AmsResult::BUSY);
    refused(tc.park_active_tool(), AmsResult::BUSY);
    CHECK(tc.sent().size() == 1);

    ToolChangerHelper docked(4);
    docked.feed_status("ready", -1);
    REQUIRE(docked.get_current_slot() == -1);
    refused(docked.park_active_tool(), AmsResult::WRONG_STATE);
    CHECK(docked.sent().empty());

    helix::AmsBackendToolChanger stopped(nullptr, nullptr);
    refused(stopped.change_tool(0), AmsResult::NOT_CONNECTED);
    refused(stopped.park_active_tool(), AmsResult::NOT_CONNECTED);
}
