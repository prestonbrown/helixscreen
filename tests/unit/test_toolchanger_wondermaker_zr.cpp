// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolchanger_wondermaker_zr.cpp
 * @brief The WonderMaker ZR Ultra row: detection, swap commands, the carriage
 *        and switch readings, the gated per-head load/unload, and its tool offsets.
 *
 * Object names are the stock ZR Ultra-S's (Makerbase Klipper, System 1.1.13):
 * custom_hall on the carriage, save_variables `current_extruder` (99 = none),
 * and per tool board `filament_switch_sensor docked<n>` / `filament<n>`.
 */

#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "tool_offset_calibration.h"
#include "tool_offsets.h"
#include "toolchanger_addon.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::test::ToolChangerHelper;

namespace {

/// A stock ZR Ultra-S. @p mounting_load adds the marker a config sets when its
/// LOAD_FILAMENT / UNLOAD_FILAMENT mount the head themselves; @p extra adds more objects.
PrinterDiscovery zr_discovery(bool mounting_load = false, std::vector<std::string> extra = {}) {
    json objects = json::array({"custom_hall",
                                "save_variables",
                                "probe",
                                "probe_air",
                                "tools_calibrate",
                                "heater_bed",
                                "heater_generic chamber",
                                "toolhead",
                                "gcode_move",
                                "configfile",
                                "extruder",
                                "extruder1",
                                "extruder2",
                                "extruder3",
                                "gcode_macro T0",
                                "gcode_macro T1",
                                "gcode_macro T2",
                                "gcode_macro T3",
                                "gcode_macro PARK_CURRENT_TOOL",
                                "gcode_macro WIPE_NOZZLE",
                                "gcode_macro LOAD_FILAMENT",
                                "gcode_macro UNLOAD_FILAMENT"});
    for (int i = 0; i < 4; ++i) {
        objects.push_back("filament_switch_sensor docked" + std::to_string(i));
        objects.push_back("filament_switch_sensor filament" + std::to_string(i));
        objects.push_back("filament_switch_sensor path_" + std::to_string(i));
    }
    if (mounting_load) {
        objects.push_back("gcode_macro _ZR_LOAD_UNLOAD_MOUNTS_TOOL");
    }
    for (const auto& name : extra) {
        objects.push_back(name);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

void wire_zr(ToolChangerHelper& tc, const PrinterDiscovery& hw) {
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(hw));
    tc.set_tool_feed(toolchanger_addon::resolve_tool_feed(hw));
}

json switch_frame(const char* prefix, std::vector<bool> detected) {
    json frame = json::object();
    for (size_t i = 0; i < detected.size(); ++i) {
        frame[std::string("filament_switch_sensor ") + prefix + std::to_string(i)] = {
            {"filament_detected", static_cast<bool>(detected[i])}};
    }
    return frame;
}

json carriage_frame(int current_extruder) {
    return json{{"save_variables", {{"variables", {{"current_extruder", current_extruder}}}}}};
}

} // namespace

TEST_CASE("A ZR Ultra is claimed by its own row", "[toolchanger][wondermaker_zr]") {
    auto hw = zr_discovery();
    REQUIRE(toolchanger_addon::present(hw));
    CHECK(toolchanger_addon::machine_name(hw) == "WonderMaker ZR");
    CHECK(toolchanger_addon::wondermaker_zr_present(hw));
    const std::vector<std::string> expected = {"save_variables",
                                               "filament_switch_sensor docked0",
                                               "filament_switch_sensor filament0",
                                               "filament_switch_sensor docked1",
                                               "filament_switch_sensor filament1",
                                               "filament_switch_sensor docked2",
                                               "filament_switch_sensor filament2",
                                               "filament_switch_sensor docked3",
                                               "filament_switch_sensor filament3"};
    CHECK(toolchanger_addon::required_status_objects(hw) == expected);
}

TEST_CASE("save_variables and filament switches alone are no ZR", "[toolchanger][wondermaker_zr]") {
    // Without the carriage's custom_hall the same objects are any multi-tool printer.
    PrinterDiscovery hw;
    hw.parse_objects(
        json::array({"save_variables", "extruder", "extruder1", "filament_switch_sensor docked0",
                     "filament_switch_sensor filament0"}));
    CHECK_FALSE(toolchanger_addon::wondermaker_zr_present(hw));
}

TEST_CASE("The ZR swaps with T<n> and PARK_CURRENT_TOOL",
          "[toolchanger][wondermaker_zr][commands]") {
    auto cmds = toolchanger_addon::resolve_tool_commands(zr_discovery());
    REQUIRE(cmds.present);
    CHECK(cmds.select_prefix == "T");
    CHECK(cmds.unselect == "PARK_CURRENT_TOOL");
    CHECK_FALSE(cmds.initialize_available);

    ToolChangerHelper tc(4);
    wire_zr(tc, zr_discovery());
    tc.feed(carriage_frame(99));
    REQUIRE(tc.change_tool(2).success());
    CHECK(tc.sent().back() == "T2");
}

TEST_CASE("Parking on the ZR sends PARK_CURRENT_TOOL", "[toolchanger][wondermaker_zr][commands]") {
    ToolChangerHelper tc(4);
    wire_zr(tc, zr_discovery());
    tc.feed(carriage_frame(1));
    REQUIRE(tc.park_active_tool().success());
    CHECK(tc.sent().back() == "PARK_CURRENT_TOOL");
}

TEST_CASE("current_extruder is the ZR's carriage reading", "[toolchanger][wondermaker_zr]") {
    const std::string zr = toolchanger_addon::kZrProviderName;
    auto mounted = toolchanger_addon::read_tool(carriage_frame(2), zr);
    REQUIRE(mounted.has_value());
    REQUIRE(mounted->current_tool.has_value());
    CHECK(*mounted->current_tool == 2);

    auto none = toolchanger_addon::read_tool(carriage_frame(99), zr);
    REQUIRE(none.has_value());
    CHECK(none->current_tool == -1);

    // The generic reader does not take save_variables for a carriage.
    CHECK_FALSE(toolchanger_addon::read_tool(carriage_frame(2)).has_value());
    // Nor does the ZR reader take a frame with nothing of its own.
    CHECK_FALSE(
        toolchanger_addon::read_tool(json{{"extruder", {{"temperature", 200.0}}}}, zr).has_value());
}

TEST_CASE("The ZR's dock and head switches are read per tool", "[toolchanger][wondermaker_zr]") {
    const std::string zr = toolchanger_addon::kZrProviderName;
    json frame = switch_frame("docked", {true, false, true, true});
    frame.update(switch_frame("filament", {true, true, false, true}));
    // The hub's tension switches share the class and must not land anywhere.
    frame["filament_switch_sensor path_1"] = {{"filament_detected", false}};
    auto r = toolchanger_addon::read_tool(frame, zr);
    REQUIRE(r.has_value());
    REQUIRE(r->docks.size() == 4);
    CHECK(r->docks[1] == std::optional<bool>(false));
    CHECK(r->docks[2] == std::optional<bool>(true));
    REQUIRE(r->head_filament.size() == 4);
    CHECK(r->head_filament[1] == std::optional<bool>(true));
    CHECK(r->head_filament[2] == std::optional<bool>(false));

    // A delta frame names only what changed.
    auto delta = toolchanger_addon::read_tool(switch_frame("filament", {false}), zr);
    REQUIRE(delta.has_value());
    CHECK(delta->docks.empty());
    REQUIRE(delta->head_filament.size() == 1);
    CHECK(delta->head_filament[0] == std::optional<bool>(false));
}

TEST_CASE("Stock ZR macros get no per-head load or unload", "[toolchanger][wondermaker_zr][feed]") {
    // The stock LOAD_FILAMENT / UNLOAD_FILAMENT T=<n> do not mount the head.
    auto feed = toolchanger_addon::resolve_tool_feed(zr_discovery(/*mounting_load=*/false));
    CHECK_FALSE(feed.present);
    CHECK_FALSE(feed.has_unload());
    CHECK(feed.unload_for(1).empty());

    ToolChangerHelper tc(4);
    wire_zr(tc, zr_discovery(false));
    tc.feed(switch_frame("filament", {true, true, true, true}));
    CHECK_FALSE(tc.slot_has_filament_at_toolhead(1));
    CHECK_FALSE(tc.traits().supports_auto_heat_on_unload);
}

TEST_CASE("Mounting ZR macros load and unload each head", "[toolchanger][wondermaker_zr][feed]") {
    auto feed = toolchanger_addon::resolve_tool_feed(zr_discovery(/*mounting_load=*/true));
    REQUIRE(feed.present);
    REQUIRE(feed.head_gcode.size() == 4);
    CHECK(feed.head_gcode[2] == "LOAD_FILAMENT T=2");
    CHECK(feed.has_unload());
    CHECK(feed.unload_for(2) == "UNLOAD_FILAMENT T=2");
    CHECK(feed.unload_for(4).empty());
}

TEST_CASE("A ZR head with filament is an unload target the firmware runs",
          "[toolchanger][wondermaker_zr][feed]") {
    ToolChangerHelper tc(4);
    wire_zr(tc, zr_discovery(/*mounting_load=*/true));
    // The firmware heats for its own load and unload: the UI preheats neither way.
    CHECK(tc.traits().supports_auto_heat_on_unload);
    CHECK(tc.head_filament_ops(1).unload == FilamentOpSupport::Automatic);

    tc.feed(carriage_frame(0));
    tc.feed(switch_frame("filament", {false, true, false, false}));
    CHECK(tc.slot_has_filament_at_toolhead(1));
    CHECK_FALSE(tc.slot_has_filament_at_toolhead(2));

    // A docked head: the firmware's unload mounts it itself.
    REQUIRE(tc.unload_filament(1).success());
    CHECK(tc.sent().back() == "UNLOAD_FILAMENT T=1");
}

TEST_CASE("A paused print refuses the ZR's mounting load and unload, not a swap",
          "[toolchanger][wondermaker_zr][feed]") {
    // Each one mounts a docked head: a tool change in the middle of the job.
    ToolChangerHelper mounting(4);
    wire_zr(mounting, zr_discovery(/*mounting_load=*/true));
    CHECK(helix::print_blocks_filament_op(PrintState::Paused,
                                          mounting.paused_refuses_filament_ops()));
    CHECK_FALSE(
        helix::print_blocks_filament_op(PrintState::Idle, mounting.paused_refuses_filament_ops()));
    // Nothing homes, so a plain swap keeps the paused-swap confirmation.
    CHECK(mounting.filament_ops_mount_head());
    CHECK_FALSE(mounting.filament_ops_self_home());

    // Stock macros offer no load or unload, so a pause keeps the usual rule.
    ToolChangerHelper stock(4);
    wire_zr(stock, zr_discovery(/*mounting_load=*/false));
    CHECK_FALSE(
        helix::print_blocks_filament_op(PrintState::Paused, stock.paused_refuses_filament_ops()));
}

namespace to_ = helix::tool_offsets;

TEST_CASE("tool offsets: the ZR's are read-only, from t<n>_offset",
          "[tool_offsets][wondermaker_zr]") {
    auto hw = zr_discovery();
    CHECK(to_::reads_axis(hw, Axis::X));
    CHECK(to_::reads_axis(hw, Axis::Z));
    CHECK_FALSE(to_::supports_per_tool_offsets(hw));
    CHECK(to_::set_tool_offset_gcode(hw, Axis::Z, 1, 50).empty());
    CHECK(to_::probe_reference_tool(hw) == std::optional<int>(0));
    CHECK(to_::probe_needs_reference_mounted(hw));

    const json frame = {{"save_variables",
                         {{"variables",
                           {{"t0_offset", json::array({0.0, 0.0, 0.0})},
                            {"t1_offset", json::array({0.139063, -0.017187, 0.076563})},
                            {"t2_offset", "not a tuple"}}}}}};
    auto reader = to_::resolve_reader(hw);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::X, 1, "T1") == 139);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Y, 1, "T1") == -17);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Z, 1, "T1") == 77);
    CHECK(to_::read_tool_offset_microns(reader, frame, Axis::Z, 0, "T0") == 0);
    CHECK_FALSE(to_::read_tool_offset_microns(reader, frame, Axis::Z, 2, "T2").has_value());
    CHECK_FALSE(to_::read_tool_offset_microns(reader, frame, Axis::Z, 3, "T3").has_value());
}

namespace cal = helix::tool_offset_calibration;

TEST_CASE("ZR_CALIBRATE_TOOL_OFFSETS opens the printer's own prompt",
          "[tool_offset_cal][wondermaker_zr]") {
    const auto procedure =
        cal::resolve_procedure(zr_discovery(false, {"gcode_macro ZR_CALIBRATE_TOOL_OFFSETS"}));
    // Its rpc answers before anything moves: never the panel, which would report a finished run.
    CHECK(procedure.kind == cal::ProcedureKind::PrinterPrompt);
    CHECK(procedure.gcode == "ZR_CALIBRATE_TOOL_OFFSETS");
    // It takes no head list, so the entry sends the bare macro.
    CHECK(procedure.subset_heads == 0);
    // It homes on its own, so an unhomed printer can start it.
    CHECK(cal::start_refusal(procedure, /*homed=*/false, /*job_holds_machine=*/false) == nullptr);
}

TEST_CASE("the ZR's stock calibration macros bring up no offsets entry",
          "[tool_offset_cal][wondermaker_zr]") {
    CHECK_FALSE(cal::supported(zr_discovery()));
    CHECK_FALSE(cal::supported(zr_discovery(false, {"gcode_macro CALIBRATE_OFFSET_ALL_RAPID_MODE",
                                                    "gcode_macro CALIBRATE_OFFSET_ALL_FINE_MODE",
                                                    "gcode_macro CALIBRATE_TOOL_OFFSET"})));
}

TEST_CASE("the ZR's macro on another printer is no offsets entry",
          "[tool_offset_cal][wondermaker_zr]") {
    PrinterDiscovery hw;
    hw.parse_objects(json::array(
        {"save_variables", "extruder", "extruder1", "gcode_macro ZR_CALIBRATE_TOOL_OFFSETS"}));
    CHECK_FALSE(cal::supported(hw));
}

TEST_CASE("on a ZR its own macro wins over klipper-toolchanger's",
          "[tool_offset_cal][wondermaker_zr]") {
    const auto hw = zr_discovery(false, {"toolchanger", "tool T0", "tool T1",
                                         "gcode_macro CALIBRATE_TOOL_OFFSETS",
                                         "gcode_macro ZR_CALIBRATE_TOOL_OFFSETS"});
    CHECK(cal::resolve_procedure(hw).gcode == "ZR_CALIBRATE_TOOL_OFFSETS");
}
