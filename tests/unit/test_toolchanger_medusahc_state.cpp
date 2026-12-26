// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolchanger_medusahc_state.cpp
 * @brief What a MedusaHC changer's status frames mean for the carriage, the
 *        action and the commands the backend is willing to send.
 *
 * Two persona discoveries: Irbis3D's controller beside klipper-toolchanger
 * ([toolchanger] + [tool Tn] + pin_watch + [medusahc]), and a changer with no
 * klipper-toolchanger at all, whose swap is the controller's own T<n>
 * ([pin_watch io] + [medusahc] + T<n> macros). The docks are the physical truth on both;
 * toolchanger.tool_number is only what SELECT_TOOL last set.
 */

#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/toolchanger_test_access.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_state.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "toolchanger_addon.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::test::ToolChangerHelper;

namespace {

/// Irbis3D's controller beside klipper-toolchanger.
PrinterDiscovery irbis_tc_discovery() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3",
                                  "pin_watch io", "medusahc", "extruder"}));
    return hw;
}

/// pin_watch and [medusahc] with T<n> macros and no klipper-toolchanger.
PrinterDiscovery standalone_discovery(int tools) {
    auto objects = json::array({"pin_watch io", "medusahc", "toolhead"});
    for (int i = 0; i < tools; ++i) {
        objects.push_back("gcode_macro T" + std::to_string(i));
        objects.push_back(i == 0 ? std::string("extruder") : "extruder" + std::to_string(i));
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// A backend wired the way set_discovery() wires @p hw.
void wire(ToolChangerHelper& tc, const PrinterDiscovery& hw) {
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(hw));
}

bool sent_contains(const ToolChangerHelper& tc, const std::string& needle) {
    return std::any_of(tc.sent().begin(), tc.sent().end(),
                       [&](const std::string& g) { return g.find(needle) != std::string::npos; });
}

} // namespace

// No swap against an unknown carriage

TEST_CASE("A rejected swap command ends the swap", "[ams][toolchanger][medusahc][state]") {
    ToolChangerHelper tc(6);
    wire(tc, standalone_discovery(6));
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}}}});

    SECTION("a gcode error ends it") {
        REQUIRE(tc.change_tool(3).success());
        REQUIRE(tc.get_current_action() == AmsAction::SELECTING);
        tc.reject_last_send(MoonrakerErrorType::JSON_RPC_ERROR, "MHC_SET: ambiguous sensor state");
        CHECK(tc.get_current_action() == AmsAction::ERROR);
        CHECK(tc.get_system_info().operation_detail == "MHC_SET: ambiguous sensor state");
        CHECK(tc.change_tool(1).success());
    }
    SECTION("a reply timeout leaves the long swap running") {
        REQUIRE(tc.change_tool(3).success());
        tc.reject_last_send(MoonrakerErrorType::TIMEOUT, "timed out");
        CHECK(tc.get_current_action() == AmsAction::SELECTING);
    }
    SECTION("a fault the frames raised is not overwritten") {
        REQUIRE(tc.change_tool(3).success());
        // The controller's own sensor flag mid-swap: a fault, with the dispatch
        // still armed.
        tc.feed(json{{"medusahc", {{"current_tool", -2}, {"sensor_error", true}}}});
        REQUIRE(tc.get_current_action() == AmsAction::ERROR);
        tc.reject_last_send(MoonrakerErrorType::JSON_RPC_ERROR, "swap failed");
        CHECK(tc.get_current_action() == AmsAction::ERROR);
    }
    SECTION("another client's swap the controller reports keeps its action") {
        REQUIRE(tc.change_tool(3).success());
        // Someone else's T1 got there first: the controller is mid-pick.
        tc.feed(json{{"medusahc", {{"operation", "picking"}}}});
        tc.reject_last_send(MoonrakerErrorType::JSON_RPC_ERROR, "MedusaHC is busy: picking");
        CHECK(tc.get_current_action() == AmsAction::SELECTING);
        CHECK(tc.get_system_info().is_busy());
        CHECK(tc.get_system_info().operation_detail == "Picking up tool");
        // Its own idle frame ends it, and the refusal is still to be read.
        tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
        CHECK_FALSE(tc.get_system_info().is_busy());
        CHECK(tc.get_system_info().operation_detail == "MedusaHC is busy: picking");
    }
}

TEST_CASE("Klipper restart: a swap latched mid-'changing' clears",
          "[ams][toolchanger][medusahc][state]") {
    ToolChangerHelper tc(6);
    wire(tc, standalone_discovery(6));
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}}}});
    tc.feed(json{{"medusahc", {{"operation", "changing"}, {"feeder_open", true}}}});
    tc.on_klipper_restarted();
    // The controller's first frame after the restart: idle, gripper closed.
    tc.feed(
        json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}, {"feeder_open", false}}}});
    CHECK(tc.get_system_info().operation_phase == -1);
}

// Recover and reset

TEST_CASE("Recover and reset send INITIALIZE_TOOLCHANGER only where it exists",
          "[ams][toolchanger][medusahc][state]") {
    SECTION("no klipper-toolchanger") {
        ToolChangerHelper tc(6);
        wire(tc, standalone_discovery(6));
        tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}}}});
        CHECK_FALSE(tc.reset_available());
        CHECK_FALSE(tc.recover_available());
        CHECK(tc.reset().result == AmsResult::NOT_SUPPORTED);
        CHECK(tc.recover().result == AmsResult::NOT_SUPPORTED);
        CHECK(tc.sent().empty());
    }
    SECTION("beside klipper-toolchanger") {
        ToolChangerHelper tc(4);
        wire(tc, irbis_tc_discovery());
        CHECK(tc.reset_available());
        CHECK(tc.recover_available());
        CHECK(tc.reset().success());
        CHECK(sent_contains(tc, "INITIALIZE_TOOLCHANGER"));
    }
}

// Physical tools, not G-code numbers

TEST_CASE("An out-of-range dock reading never becomes the current slot",
          "[ams][toolchanger][medusahc][state]") {
    const bool beside = GENERATE(true, false);
    CAPTURE(beside);
    const int tools = beside ? 4 : 6;
    ToolChangerHelper tc(tools);
    wire(tc, beside ? irbis_tc_discovery() : standalone_discovery(tools));
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 1}}}});
    REQUIRE(tc.get_current_slot() == 1);
    tc.feed(json{{"medusahc", {{"current_tool", tools + 1}, {"tool_count", tools + 2}}}});
    CHECK(tc.get_current_slot() == 1);
    CHECK(tc.get_current_tool() < tools);
    for (int i = 0; i < tools; ++i) {
        CHECK((i == 1) == (tc.get_slot_info(i).status == SlotStatus::LOADED));
    }
}

// Remapping on a changer with no ASSIGN_TOOL

TEST_CASE("A MedusaHC refuses a firmware remap and leaves the table alone",
          "[ams][toolchanger][medusahc][tool_map]") {
    // Its T<n> macros name the physical tool, and ASSIGN_TOOL never changes
    // them, so a tool map is applied by rewriting the file.
    const bool beside = GENERATE(true, false);
    CAPTURE(beside);
    ToolChangerHelper tc(6);
    wire(tc, beside ? irbis_tc_discovery() : standalone_discovery(6));
    CHECK(tc.get_remap_strategy() == AmsBackend::RemapStrategy::GcodeRewrite);
    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 0}}}});

    SECTION("set_tool_mapping") {
        REQUIRE_FALSE(tc.set_tool_mapping(0, 2).success());
    }
    SECTION("a slot edit that moves the tool number") {
        SlotInfo edit = tc.get_slot_info(2);
        edit.mapped_tool = 0;
        edit.material = "PETG";
        const AmsError err = helix::test::apply_edit(tc, 2, edit);
        CHECK_FALSE(err.success());
        // The filament half of the edit still lands.
        CHECK(tc.get_slot_info(2).material == "PETG");
    }
    const auto map = tc.get_tool_mapping();
    CHECK(map[0] == 0);
    CHECK(map[2] == 2);
    CHECK(tc.get_slot_info(0).mapped_tool == 0);
    CHECK(tc.get_slot_info(2).mapped_tool == 2);
    CHECK_FALSE(sent_contains(tc, "ASSIGN_TOOL"));
}

TEST_CASE("Beside klipper-toolchanger a MedusaHC mounts with T<n> and parks with its own drop",
          "[ams][toolchanger][medusahc][commands]") {
    // klipper-toolchanger's SELECT_TOOL/UNSELECT_TOOL do not move this
    // hardware; the controller's own T<n> macros do.
    ToolChangerHelper tc(4);
    wire(tc, irbis_tc_discovery());
    tc.feed(json{{"toolchanger", {{"status", "ready"}, {"tool_number", 0}}},
                 {"medusahc", {{"operation", "idle"}, {"current_tool", 0}}}});

    REQUIRE(tc.change_tool(2).success());
    CHECK(tc.sent().back() == "T2");

    tc.feed(json{{"medusahc", {{"operation", "idle"}, {"current_tool", 2}}}});
    tc.ack_last();
    REQUIRE(tc.park_active_tool().success());
    // No DROP_TOOL macro in this config: the controller's pair it wraps.
    CHECK(tc.sent().back() == "MHC_DROP\nMHC_CLOSE");
    CHECK_FALSE(sent_contains(tc, "SELECT_TOOL"));
}
