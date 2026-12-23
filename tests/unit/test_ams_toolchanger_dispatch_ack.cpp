// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// klipper-toolchanger's optimistic SELECTING is ended by the macro ack (#1183): a
// SELECT_TOOL of the mounted tool is a firmware no-op, so no status frame ever arrives.

#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_toolchanger.h"
#include "ams_types.h"
#include "printer_discovery.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::test::ToolChangerHelper;
using json = nlohmann::json;

TEST_CASE("A no-op mount ends on the macro ack and does not lock out the next",
          "[ams][toolchanger][dispatch][1183][1199]") {
    ToolChangerHelper h(5);
    h.feed_status("ready", 4);
    std::vector<helix::AmsAction> trace;
    h.set_event_callback([&](const std::string& event, const std::string&) {
        if (event == helix::AmsBackend::EVENT_STATE_CHANGED) {
            trace.push_back(h.get_current_action());
        }
    });

    REQUIRE(h.change_tool(4).success());
    CHECK(h.sent() == std::vector<std::string>{"SELECT_TOOL TOOL=\"tool T4\""});
    // The panel's completion observer must see the operation start before it ends.
    CHECK(std::find(trace.begin(), trace.end(), helix::AmsAction::SELECTING) != trace.end());

    REQUIRE(h.ack_count() == 1);
    h.ack(0);
    REQUIRE_FALSE(trace.empty());
    CHECK(trace.back() == helix::AmsAction::IDLE);
    REQUIRE_FALSE(h.get_system_info().is_busy());

    // Parallel heads never unload first: the swap arm would mount the remapped
    // tool number instead of the slot the user tapped.
    CHECK_FALSE(h.needs_unload_before_load(h.get_system_info(), /*target_slot=*/2));
    REQUIRE(h.change_tool(2).success());
    REQUIRE(h.sent().size() == 2);
    CHECK(h.sent()[1] == "SELECT_TOOL TOOL=\"tool T2\"");
}

TEST_CASE("Toolchanger macro ack does not truncate a real tool change",
          "[ams][toolchanger][dispatch][1183]") {
    ToolChangerHelper h(5);
    h.feed_status("ready", 0);

    REQUIRE(h.change_tool(3).success());
    REQUIRE(h.ack_count() == 1);

    // For a real change the ack lands before the carriage finishes, so it must
    // not end the operation.
    h.feed(json{{"toolchanger", {{"status", "changing"}}}});
    REQUIRE(h.get_current_action() == helix::AmsAction::SELECTING);

    h.ack(0);
    CHECK(h.get_current_action() == helix::AmsAction::SELECTING);

    // Only the firmware's own terminal frame ends it, and says so to the UI.
    int changes = 0;
    h.set_event_callback([&](const std::string& event, const std::string&) {
        changes += event == helix::AmsBackend::EVENT_STATE_CHANGED;
    });
    h.feed(json{{"toolchanger", {{"status", "ready"}, {"tool_number", 3}}}});
    CHECK(h.get_current_action() == helix::AmsAction::IDLE);
    CHECK(changes > 0);
}

// Which argument form SELECT_TOOL takes

TEST_CASE("A changer whose SELECT_TOOL takes only tool numbers mounts with T=",
          "[ams][toolchanger][dispatch][commands]") {
    // [ff_toolchange] publishes klipper-toolchanger's status objects but its
    // SELECT_TOOL/UNSELECT_TOOL parse only T=<n> or TOOL=T<n>: a quoted
    // TOOL="tool T0" is rejected before anything moves.
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3",
                                  "ff_tool 0", "ff_toolchange", "ff_tool_offset", "extruder"}));
    ToolChangerHelper h(4);
    h.set_tool_commands(helix::toolchanger_addon::resolve_tool_commands(hw));
    h.feed_status("ready", -1);

    REQUIRE(h.change_tool(0).success());
    REQUIRE(h.sent().size() == 1);
    CHECK(h.sent()[0] == "SELECT_TOOL T=0");
    h.ack(0);

    h.feed_status("ready", 0);
    REQUIRE(h.park_active_tool().success());
    REQUIRE(h.sent().size() == 2);
    CHECK(h.sent()[1] == "UNSELECT_TOOL");

    // No ASSIGN_TOOL and no INITIALIZE_TOOLCHANGER behind that toolchanger object.
    CHECK_FALSE(h.reset_available());
}
