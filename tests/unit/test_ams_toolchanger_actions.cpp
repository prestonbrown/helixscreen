// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_toolchanger_actions.cpp
 * @brief What a klipper-toolchanger backend refuses from the clickable toolhead.
 *
 * - A second swap or a park while a swap is in flight is busy
 * - Load and Unload never mount or park: without a feed they refuse
 * - A tool number past the tools is refused
 * - A park with nothing mounted is refused
 * - Nothing runs on a backend that never started
 * - No entry or toolhead sensor is published
 */

#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_toolchanger.h"
#include "ams_types.h"

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using helix::AmsResult;
using helix::test::ToolChangerHelper;

namespace {

/// Four tools, T0 on the carriage.
struct ReadyChanger : ToolChangerHelper {
    ReadyChanger() : ToolChangerHelper(4) {
        feed_status("ready", 0);
    }
};

} // namespace

TEST_CASE("A tool changer refuses a second operation while a swap is in flight",
          "[ams][toolchanger][toolchanger_actions]") {
    ReadyChanger tc;
    // The firmware has not acknowledged the swap, so it is still running.
    REQUIRE(tc.change_tool(1));
    REQUIRE(tc.get_current_action() != AmsAction::IDLE);

    SECTION("another swap") {
        const auto second = tc.change_tool(2);
        CHECK_FALSE(second);
        CHECK(second.result == AmsResult::BUSY);
    }
    SECTION("a park") {
        const auto park = tc.park_active_tool();
        CHECK_FALSE(park);
        CHECK(park.result == AmsResult::BUSY);
    }
    CHECK(tc.sent().size() == 1);
}

TEST_CASE("A tool changer with no feed refuses Load and Unload",
          "[ams][toolchanger][toolchanger_actions]") {
    ReadyChanger tc;
    REQUIRE(tc.get_current_slot() == 0);

    const auto load = tc.load_filament(1);
    CHECK_FALSE(load);
    CHECK(load.result == AmsResult::NOT_SUPPORTED);
    CHECK_FALSE(load.user_msg.empty());

    const auto unload = tc.unload_filament(0);
    CHECK_FALSE(unload);
    CHECK(unload.result == AmsResult::NOT_SUPPORTED);

    // Neither refusal mounted, parked or started anything.
    CHECK(tc.sent().empty());
    CHECK(tc.get_current_action() == AmsAction::IDLE);
    CHECK(tc.get_current_slot() == 0);
    CHECK(tc.head_filament_ops(0).load == helix::FilamentOpSupport::Manual);
}

TEST_CASE("A tool changer refuses a tool number past its tools",
          "[ams][toolchanger][toolchanger_actions]") {
    ReadyChanger tc;
    for (int tool : {-1, 4, 99}) {
        CAPTURE(tool);
        const auto result = tc.change_tool(tool);
        CHECK_FALSE(result);
        CHECK(result.result == AmsResult::INVALID_SLOT);
    }
    CHECK(tc.sent().empty());
}

TEST_CASE("A tool changer refuses a park with nothing mounted",
          "[ams][toolchanger][toolchanger_actions]") {
    ToolChangerHelper tc(4);
    tc.feed_status("ready", -1);
    REQUIRE(tc.get_current_slot() == -1);

    const auto park = tc.park_active_tool();
    CHECK_FALSE(park);
    CHECK(park.result == AmsResult::WRONG_STATE);
    CHECK(tc.sent().empty());
}

TEST_CASE("A tool changer that never started refuses swaps and parks",
          "[ams][toolchanger][toolchanger_actions]") {
    helix::AmsBackendToolChanger tc(nullptr, nullptr);

    const auto change = tc.change_tool(0);
    CHECK_FALSE(change);
    CHECK(change.result == AmsResult::NOT_CONNECTED);

    const auto park = tc.park_active_tool();
    CHECK_FALSE(park);
    CHECK(park.result == AmsResult::NOT_CONNECTED);
}

TEST_CASE("A tool changer publishes no entry or toolhead sensor",
          "[ams][toolchanger][entry_sensor]") {
    // klipper-toolchanger publishes no per-tool filament sensor.
    ReadyChanger tc;
    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        CHECK_FALSE(tc.slot_has_prep_sensor(i));
    }
    const auto info = tc.get_system_info();
    REQUIRE_FALSE(info.units.empty());
    CHECK_FALSE(info.units[0].has_toolhead_sensor);
}
