// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_manual_pull_prompt.h"

#include "../test_helpers/step_operation_helpers.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "ams_remap.h"
#include "core/update_queue.h"
#include "filament_op_dispatch.h"
#include "filament_op_execute.h"
#include "filament_op_slot_resolver.h"
#include "lane_source_store.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "standard_macros.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/toolchanger_test_access.h"
#include "test_helpers/zmod_c5_wiring.h"
#include "tool_offset_calibration.h"
#include "toolchanger_addon.h"

#include <chrono>
#include <fstream>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using helix::test::ToolChangerHelper;
using helix::test::wire_zmod;
using helix::test::zmod_c5_discovery;

namespace {

/// The C5 with Z-Mod 1.7.4's afclite shim: the AFC objects it registers, with a
/// lane per head. `lanes` names the AFC_lane objects it publishes.
PrinterDiscovery zmod_c5_afclite_discovery(const std::vector<std::string>& lanes = {"E0", "E1",
                                                                                    "E2", "E3"}) {
    json objects = json::array({"zmod", "zmod_color", "save_variables", "zmod_afclite", "AFC",
                                "AFC_unit C5", "extruder", "extruder1", "extruder2", "extruder3",
                                "heater_bed", "toolhead", "gcode_move", "configfile"});
    for (const auto& lane : lanes) {
        objects.push_back("AFC_lane " + lane);
    }
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// The C5 with Z-Mod's built-in AFC emulation (AFC=1): `AFC`, one `AFC_IFS`
/// unit and `AFC_lane lane1..4`, lane N on head N-1, and no zmod_afclite.
PrinterDiscovery zmod_c5_builtin_afc_discovery() {
    json objects = json::array({"zmod", "zmod_color", "save_variables", "AFC", "AFC_IFS IFS",
                                "AFC_lane lane1", "AFC_lane lane2", "AFC_lane lane3",
                                "AFC_lane lane4", "extruder", "extruder1", "extruder2", "extruder3",
                                "heater_bed", "toolhead", "gcode_move", "configfile"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// An AD5X on Z-Mod: zmod_color is there too, the carriage grab buttons are not.
PrinterDiscovery zmod_ad5x_discovery() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"zmod", "zmod_color", "zmod_ifs", "save_variables", "extruder",
                                  "heater_bed", "toolhead", "gcode_move", "configfile"}));
    return hw;
}

/// wire_zmod() plus the feed this discovery offers.
void wire_zmod_with(ToolChangerHelper& tc, const PrinterDiscovery& hw) {
    tc.set_tool_commands(toolchanger_addon::resolve_tool_commands(hw));
    tc.set_tool_sensor(toolchanger_addon::resolve_tool_sensor(hw));
    tc.set_tool_feed(toolchanger_addon::resolve_tool_feed(hw));
}

} // namespace

TEST_CASE("A Creator 5 Pro on Z-Mod is claimed by the Z-Mod row", "[toolchanger][zmod]") {
    auto hw = zmod_c5_discovery();
    REQUIRE(toolchanger_addon::present(hw));
    CHECK(toolchanger_addon::machine_name(hw) == "Creator 5 Pro");
    CHECK(toolchanger_addon::required_status_objects(hw) == std::vector<std::string>{"zmod_color"});
    CHECK_FALSE(hw.has_tool_changer());
}

TEST_CASE("An AD5X on Z-Mod is not a tool changer", "[toolchanger][zmod]") {
    CHECK_FALSE(toolchanger_addon::present(zmod_ad5x_discovery()));
}

TEST_CASE("Z-Mod swaps with its own commands", "[toolchanger][zmod][commands]") {
    auto cmds = toolchanger_addon::resolve_tool_commands(zmod_c5_discovery());
    REQUIRE(cmds.present);
    CHECK(cmds.select_prefix == "_T_IN T=");
    CHECK(cmds.unselect == "_T_OUT");
}

TEST_CASE("Mounting on Z-Mod sends _T_IN", "[toolchanger][zmod][commands]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    REQUIRE(tc.change_tool(2).success());
    CHECK(tc.sent().back() == "_T_IN T=2");
}

TEST_CASE("Parking on Z-Mod sends _T_OUT", "[toolchanger][zmod][commands]") {
    // Separate from mounting: the helper never acks gcode, so a mount stays in
    // flight and a following park would be refused as busy.
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});
    REQUIRE(tc.park_active_tool().success());
    CHECK(tc.sent().back() == "_T_OUT");
}

TEST_CASE("zmod_color.active_tool_id is the carriage reading", "[toolchanger][zmod]") {
    auto mounted = toolchanger_addon::read_tool(json{{"zmod_color", {{"active_tool_id", 2}}}});
    REQUIRE(mounted.has_value());
    CHECK(mounted->current_tool == 2);
    CHECK_FALSE(mounted->sensor_error);

    auto empty = toolchanger_addon::read_tool(json{{"zmod_color", {{"active_tool_id", -1}}}});
    REQUIRE(empty.has_value());
    CHECK(empty->current_tool == -1);
    CHECK_FALSE(empty->sensor_error);

    auto conflict = toolchanger_addon::read_tool(json{{"zmod_color", {{"active_tool_id", -2}}}});
    REQUIRE(conflict.has_value());
    CHECK(conflict->sensor_error);
}

TEST_CASE("A zmod_color frame without active_tool_id is no carriage news", "[toolchanger][zmod]") {
    CHECK_FALSE(
        toolchanger_addon::read_tool(json{{"zmod_color", {{"slots", json::array()}}}}).has_value());
}

TEST_CASE("The backend follows the Z-Mod carriage", "[toolchanger][zmod]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    CHECK(tc.get_current_tool() == 1);
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    CHECK(tc.get_current_tool() == -1);
    // At rest, disagreeing buttons are a fault the user has to see.
    tc.feed(json{{"zmod_color", {{"active_tool_id", -2}}}});
    CHECK(tc.get_system_info().action == AmsAction::ERROR);
}

TEST_CASE("A dock sensor fault clears when the sensors agree again", "[toolchanger][zmod]") {
    // Z-Mod publishes no phase word and no toolchanger status, so nothing else
    // would ever move the unit out of the error the fault raised.
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", -2}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(tc.get_current_tool() == 1);
}

TEST_CASE("Z-Mod has no feeder and offers no feeder macros", "[toolchanger][zmod][feeder]") {
    auto hw = zmod_c5_discovery();
    CHECK_FALSE(toolchanger_addon::resolve_feeder(hw).present);
    CHECK(toolchanger_addon::feeder_macro_candidates(hw).empty());
}

namespace {

json full_zmod_color_frame() {
    json palette = json::array();
    for (const char* hex : {"FFFFFF", "FEF043", "0ACC38", "F72224", "161616"}) {
        palette.push_back(hex);
    }
    return json{
        {"zmod_color",
         {{"active_tool_id", -1},
          {"valid_types", json::array({"PLA", "PETG", "ABS", "?"})},
          {"palette", palette},
          {"slots", json::array({{{"ID", "1"}, {"Material", "PLA"}, {"HEX", "FFFFFF"}},
                                 {{"ID", "2"}, {"Material", "PETG"}, {"HEX", "0ACC38"}},
                                 {{"ID", "3"}, {"Material", "?"}, {"HEX", ""}},
                                 {{"ID", "4"}, {"Material", "ABS"}, {"HEX", "161616"}}})}}}};
}

void wire_material_source(ToolChangerHelper& tc) {
    tc.set_material_source(toolchanger_addon::resolve_material_source(zmod_c5_discovery()));
}

} // namespace

TEST_CASE("Z-Mod publishes each head's material and colour", "[toolchanger][zmod][material]") {
    helix::ams::reset_lane_sources();
    // Registered, because lane_id() answers kInvalidLaneId for a backend
    // AmsState does not know, and the lane funnels drop what that id names.
    helix::test::RegisteredBackend<ToolChangerHelper> tc_reg(4);
    ToolChangerHelper& tc = *tc_reg;
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());

    auto vc = helix::ams::lane_sources(tc.lane_id(1)).firmware;
    REQUIRE(vc.has_value());
    CHECK(vc->material == std::optional<std::string>("PETG"));
    CHECK(vc->color_rgb == std::optional<uint32_t>(0x0ACC38));

    const auto info = tc.get_system_info();
    CHECK(info.units[0].slots[1].material == "PETG");
    CHECK(info.units[0].slots[1].color_rgb == 0x0ACC38);
    // "?" is the firmware saying nothing is set.
    auto unset = helix::ams::lane_sources(tc.lane_id(2)).firmware;
    REQUIRE(unset.has_value());
    CHECK_FALSE(unset->material.has_value());
}

TEST_CASE("A frame without slots leaves the firmware reading standing",
          "[toolchanger][zmod][material]") {
    helix::ams::reset_lane_sources();
    helix::test::RegisteredBackend<ToolChangerHelper> tc_reg(4);
    ToolChangerHelper& tc = *tc_reg;
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});

    auto vc = helix::ams::lane_sources(tc.lane_id(1)).firmware;
    REQUIRE(vc.has_value());
    CHECK(vc->material == std::optional<std::string>("PETG"));
}

TEST_CASE("Z-Mod's valid types are the supported materials", "[toolchanger][zmod][material]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    wire_material_source(tc);
    CHECK_FALSE(tc.get_supported_materials().has_value());
    tc.feed(full_zmod_color_frame());
    auto types = tc.get_supported_materials();
    REQUIRE(types.has_value());
    CHECK(*types == std::vector<std::string>{"PLA", "PETG", "ABS"});
}

TEST_CASE("A changer without a material source files no firmware reading",
          "[toolchanger][zmod][material]") {
    helix::ams::reset_lane_sources();
    helix::test::RegisteredBackend<ToolChangerHelper> tc_reg(4); // no wire_material_source
    ToolChangerHelper& tc = *tc_reg;
    wire_zmod(tc);
    tc.feed(full_zmod_color_frame());
    CHECK_FALSE(helix::ams::lane_sources(tc.lane_id(1)).firmware.has_value());
    CHECK_FALSE(tc.get_supported_materials().has_value());
}

namespace {

/// Slot as the editor hands it over: the current slot with the user's change.
SlotInfo edited(const ToolChangerHelper& tc, int slot, std::optional<uint32_t> rgb,
                std::optional<std::string> material) {
    SlotInfo info = tc.get_system_info().units[0].slots[static_cast<size_t>(slot)];
    if (rgb) {
        info.color_rgb = *rgb;
    }
    if (material) {
        info.material = *material;
    }
    return info;
}

size_t zcolor_sends(const ToolChangerHelper& tc) {
    size_t n = 0;
    for (const auto& g : tc.sent()) {
        n += g.rfind("CHANGE_ZCOLOR", 0) == 0 ? 1 : 0;
    }
    return n;
}

} // namespace

TEST_CASE("A colour outside the palette is snapped", "[toolchanger][zmod][material][write]") {
    helix::ams::reset_lane_sources();
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());

    const SlotInfo before = tc.get_system_info().units[0].slots[0];
    REQUIRE(tc.commit_user_edit(0, before, edited(tc, 0, 0xE01010, std::nullopt)).success());
    REQUIRE_FALSE(tc.sent().empty());
    CHECK(tc.sent().back() == "CHANGE_ZCOLOR SLOT=1 HEX=F72224 TYPE=PLA SILENT=1");
}

TEST_CASE("A material outside the firmware's types is mapped to one of them",
          "[toolchanger][zmod][material][write]") {
    helix::ams::reset_lane_sources();
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());

    const SlotInfo before = tc.get_system_info().units[0].slots[1];
    REQUIRE(tc.commit_user_edit(1, before, edited(tc, 1, std::nullopt, "PETG-CF")).success());
    CHECK(tc.sent().back() == "CHANGE_ZCOLOR SLOT=2 HEX=0ACC38 TYPE=PETG SILENT=1");
}

TEST_CASE("An edit that changes neither colour nor material sends nothing",
          "[toolchanger][zmod][material][write]") {
    helix::ams::reset_lane_sources();
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());

    SlotInfo info = tc.get_system_info().units[0].slots[0];
    const SlotInfo before = info;
    info.brand = "Polymaker";
    REQUIRE(tc.commit_user_edit(0, before, info).success());
    CHECK(zcolor_sends(tc) == 0);
}

TEST_CASE("An unsafe type is refused", "[toolchanger][zmod][material][write]") {
    helix::ams::reset_lane_sources();
    // Registered, because the refusal must also leave the lane model untouched.
    helix::test::RegisteredBackend<ToolChangerHelper> tc_reg(4);
    ToolChangerHelper& tc = *tc_reg;
    wire_zmod(tc);
    wire_material_source(tc);
    json frame = full_zmod_color_frame();
    frame["zmod_color"]["valid_types"] = json::array({"PLA;M112", "?"});
    tc.feed(frame);

    const SlotInfo before = tc.get_system_info().units[0].slots[0];
    const auto record_before = ToolChangerTestAccess::get_override(tc, 0);
    auto err = tc.commit_user_edit(0, before, edited(tc, 0, 0xF72224, "PLA;M112"));
    CHECK_FALSE(err.success());
    CHECK_FALSE(err.partially_applied);
    CHECK(zcolor_sends(tc) == 0);
    // The refusal changes nothing: the slot keeps the firmware reading and the
    // record keeps what the firmware stated.
    const SlotInfo after = tc.get_system_info().units[0].slots[0];
    CHECK(after.material == before.material);
    CHECK(after.color_rgb == before.color_rgb);
    const auto record_after = ToolChangerTestAccess::get_override(tc, 0);
    REQUIRE(record_after.has_value() == record_before.has_value());
    if (record_after) {
        CHECK(record_after->material == record_before->material);
        CHECK(record_after->color_rgb == record_before->color_rgb);
        CHECK(record_after->brand.empty());
    }
    CHECK_FALSE(helix::ams::lane_sources(tc.lane_id(0)).pending.has_value());
}

namespace {
/// The firmware's frame after head 1 states @p material in @p hex.
json head1_states(const char* material, const char* hex) {
    json frame = full_zmod_color_frame();
    frame["zmod_color"]["slots"][0] = {{"ID", "1"}, {"Material", material}, {"HEX", hex}};
    return frame;
}
} // namespace

TEST_CASE("A cleared head reads unset while the firmware states what the Clear wrote",
          "[toolchanger][zmod][material][write][clear]") {
    helix::ams::reset_lane_sources();
    helix::test::RegisteredBackend<ToolChangerHelper> tc_reg(4);
    ToolChangerHelper& tc = *tc_reg;
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());

    const SlotInfo before = tc.get_system_info().units[0].slots[0];
    REQUIRE(before.material == "PLA");
    SlotInfo cleared = before;
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    REQUIRE(tc.commit_user_edit(0, before, cleared).success());
    // The firmware is written a type it accepts and its nearest colour.
    REQUIRE_FALSE(tc.sent().empty());
    CHECK(tc.sent().back() == "CHANGE_ZCOLOR SLOT=1 HEX=0ACC38 TYPE=PLA SILENT=1");

    CHECK(tc.get_system_info().units[0].slots[0].material.empty());
    // Its echo of that write is no choice anyone made.
    tc.feed(head1_states("PLA", "0ACC38"));
    SlotInfo shown = tc.get_system_info().units[0].slots[0];
    CHECK(shown.material.empty());
    CHECK(shown.color_rgb == kAmsDefaultSlotColor);
    CHECK_FALSE(
        helix::ams::lane_sources(tc.lane_id(0))
            .firmware.value_or(helix::ams::Observation(helix::ams::ObservationSource::Firmware))
            .material.has_value());

    // Anything else it states afterwards is the firmware's word again.
    tc.feed(head1_states("PETG", "F72224"));
    shown = tc.get_system_info().units[0].slots[0];
    CHECK(shown.material == "PETG");
    CHECK(shown.color_rgb == 0xF72224);
    // And the same pair, stated later, is a real PLA.
    tc.feed(head1_states("PLA", "0ACC38"));
    shown = tc.get_system_info().units[0].slots[0];
    CHECK(shown.material == "PLA");
}

TEST_CASE("Choosing the very pair a Clear wrote reads as chosen",
          "[toolchanger][zmod][material][write][clear]") {
    helix::ams::reset_lane_sources();
    helix::test::RegisteredBackend<ToolChangerHelper> tc_reg(4);
    ToolChangerHelper& tc = *tc_reg;
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());

    const SlotInfo before = tc.get_system_info().units[0].slots[0];
    SlotInfo cleared = before;
    cleared.material.clear();
    cleared.color_rgb = kAmsDefaultSlotColor;
    REQUIRE(tc.commit_user_edit(0, before, cleared).success());
    tc.feed(head1_states("PLA", "0ACC38"));
    REQUIRE(tc.get_system_info().units[0].slots[0].material.empty());

    SlotInfo chosen = cleared;
    chosen.material = "PLA";
    chosen.color_rgb = 0x0ACC38;
    REQUIRE(tc.commit_user_edit(0, cleared, chosen).success());
    tc.feed(head1_states("PLA", "0ACC38"));
    CHECK(tc.get_system_info().units[0].slots[0].material == "PLA");
    CHECK(tc.get_system_info().units[0].slots[0].color_rgb == 0x0ACC38);
    // The firmware's statement counts again: it is no stand-in for "nothing".
    const auto stated = helix::ams::lane_sources(tc.lane_id(0)).firmware;
    REQUIRE(stated.has_value());
    CHECK(stated->material == std::optional<std::string>("PLA"));
}

TEST_CASE("A failed firmware write still declares the rest of the edit",
          "[toolchanger][zmod][material][write]") {
    helix::ams::reset_lane_sources();
    helix::test::RegisteredBackend<ToolChangerHelper> tc_reg(4);
    ToolChangerHelper& tc = *tc_reg;
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());

    SlotInfo info = edited(tc, 0, 0xF72224, "ABS");
    info.brand = "Polymaker";
    const SlotInfo before = tc.get_system_info().units[0].slots[0];
    tc.set_fail_gcode(true);
    auto err = tc.commit_user_edit(0, before, info);
    CHECK_FALSE(err.success());
    // The colour and material reached everything but the firmware; the brand
    // is still the user's statement and must be declared on the lane.
    CHECK(err.partially_applied);
    CHECK(zcolor_sends(tc) == 1);
    auto user = helix::ams::lane_sources(tc.lane_id(0)).pending;
    REQUIRE(user.has_value());
    CHECK(user->brand == std::optional<std::string>("Polymaker"));
}

TEST_CASE("A slots-only frame keeps the latched palette and types",
          "[toolchanger][zmod][material][write]") {
    helix::ams::reset_lane_sources();
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());
    json slots_only = full_zmod_color_frame();
    slots_only["zmod_color"].erase("palette");
    slots_only["zmod_color"].erase("valid_types");
    tc.feed(slots_only);

    const SlotInfo before = tc.get_system_info().units[0].slots[0];
    REQUIRE(tc.commit_user_edit(0, before, edited(tc, 0, 0xE01010, std::nullopt)).success());
    CHECK(tc.sent().back() == "CHANGE_ZCOLOR SLOT=1 HEX=F72224 TYPE=PLA SILENT=1");
    auto types = tc.get_supported_materials();
    REQUIRE(types.has_value());
    CHECK(*types == std::vector<std::string>{"PLA", "PETG", "ABS"});
}

TEST_CASE("Z-Mod's swap narration classifies into phase words", "[toolchanger][zmod][steps]") {
    // Marker text is verbatim from field bundle 5WSPTZBL's klippy log, with the
    // respond_info framing the wire adds.
    auto grab = toolchanger_addon::parse_zmod_marker("// Grab attempt for T0: 1 of 5...");
    REQUIRE(grab.has_value());
    CHECK(grab->operation == "picking");
    CHECK(grab->phase_names_direction);

    auto unload = toolchanger_addon::parse_zmod_marker("// Unload attempt for T2: 3 of 5...");
    REQUIRE(unload.has_value());
    CHECK(unload->operation == "dropping");
    CHECK(unload->phase_names_direction);

    auto t_in = toolchanger_addon::parse_zmod_marker("X-Offset: 0.0000 _T_IN");
    REQUIRE(t_in.has_value());
    CHECK(t_in->operation == "picking");

    auto t_out = toolchanger_addon::parse_zmod_marker("Z-Offset: 0.0000 _T_OUT");
    REQUIRE(t_out.has_value());
    CHECK(t_out->operation == "dropping");

    // Console lines the swap macros never emit, including T_INFO's own tool
    // table: without a marker token there is no phase to report.
    CHECK_FALSE(toolchanger_addon::parse_zmod_marker("ok").has_value());
    CHECK_FALSE(toolchanger_addon::parse_zmod_marker("// T0: home").has_value());
    CHECK_FALSE(toolchanger_addon::parse_zmod_marker("// Slot 1 Config (PLA):").has_value());
    CHECK_FALSE(toolchanger_addon::parse_zmod_marker("// Door: Close").has_value());

    // The COLOR dialog's buttons name `_T_IN_ZCOLOR` as their gcode (verbatim
    // from a Creator 5's console). Showing a button starts no swap.
    CHECK_FALSE(toolchanger_addon::parse_zmod_marker(
                    "// action:prompt_button Grab|_T_IN_ZCOLOR SLOT=1 NAPR=0 HIDE=1|primary")
                    .has_value());
    CHECK_FALSE(toolchanger_addon::parse_zmod_marker(
                    "// action:prompt_button Load|_T_IN_ZCOLOR SLOT=2 NAPR=1 HIDE=1|primary")
                    .has_value());
}

TEST_CASE("Z-Mod's COLOR dialog buttons leave the changer idle", "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    REQUIRE_FALSE(tc.get_system_info().is_busy());

    ToolChangerTestAccess::feed_zmod_marker(
        tc, "// action:prompt_button Grab|_T_IN_ZCOLOR SLOT=1 NAPR=0 HIDE=1|primary");
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "// action:prompt_button Load|_T_IN_ZCOLOR SLOT=1 NAPR=1 HIDE=1|primary");

    CHECK_FALSE(tc.get_system_info().is_busy());
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("Z-Mod's markers light the swap step bar", "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});

    // The direction capability is known from the provider row (the dialect's
    // markers are directional by construction), so the bar exists the moment a
    // swap is dispatched — before the first marker lands. Nothing to dock on a
    // fresh mount, nothing to pick up on an unmount.
    CHECK(step_labels(tc.get_operation_step_model(StepOperationType::LOAD_SWAP)) ==
          std::vector<std::string>{"Dock tool", "Pick up tool"});
    CHECK(step_labels(tc.get_operation_step_model(StepOperationType::LOAD_FRESH)) ==
          std::vector<std::string>{"Pick up tool"});
    CHECK(step_labels(tc.get_operation_step_model(StepOperationType::UNLOAD)) ==
          std::vector<std::string>{"Dock tool"});
    // But at rest there is no step to be on.
    CHECK(tc.get_system_info().operation_phase < 0);

    // The active step operation is process-wide; restore the default for later
    // cases in other files.
    struct RestoreStepOperation {
        ~RestoreStepOperation() {
            AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
        }
    } restore_step_operation;

    ToolChangerTestAccess::feed_zmod_marker(tc, "// Unload attempt for T1: 1 of 5...");
    CHECK(tc.get_system_info().action == AmsAction::UNLOADING);
    // Default active operation is LOAD_SWAP: docking is its first step.
    REQUIRE(tc.get_system_info().operation_phase == 0);

    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T2: 1 of 5...");
    CHECK(tc.get_system_info().action == AmsAction::SELECTING);
    CHECK(tc.get_system_info().operation_phase == 1); // Pick up tool

    // The markers are a phase source, not a tool sensor: the carriage reading
    // is still zmod_color's alone.
    CHECK(tc.get_current_tool() == 1);
}

TEST_CASE("Z-Mod's endless spool is firmware-managed and always on", "[toolchanger][zmod]") {
    using namespace helix::printer;
    ToolChangerHelper zmod_tc(4);
    wire_zmod(zmod_tc);
    const auto caps = zmod_tc.get_endless_spool_capabilities();
    CHECK(caps.available());
    CHECK(caps.provider == "zmod");
    CHECK(caps.enabled == EndlessSpoolEnabled::On);
    CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
    CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);

    // Any other tool changer keeps the base default: nothing to switch to when
    // every tool is its own path and no firmware speaks for them.
    ToolChangerHelper plain(2);
    CHECK_FALSE(plain.get_endless_spool_capabilities().available());
}

TEST_CASE("T_INFO rows classify into dock and carriage facts", "[toolchanger][zmod][tinfo]") {
    bool ended = true;
    auto head = toolchanger_addon::parse_zmod_tinfo_line("// T1: HEAD", ended);
    REQUIRE(head.has_value());
    CHECK(head->current_tool == 1);
    CHECK_FALSE(ended);

    auto home = toolchanger_addon::parse_zmod_tinfo_line("// T0: home", ended);
    REQUIRE(home.has_value());
    REQUIRE(home->docks.size() == 1);
    CHECK(home->docks[0].has_value());
    CHECK(*home->docks[0]);

    auto both = toolchanger_addon::parse_zmod_tinfo_line("// T2: ERROR (both)", ended);
    REQUIRE(both.has_value());
    CHECK(both->sensor_error);

    // Undefined state says nothing for that tool; other console lines say
    // nothing at all.
    CHECK_FALSE(toolchanger_addon::parse_zmod_tinfo_line("// T3: ?", ended).has_value());
    CHECK_FALSE(toolchanger_addon::parse_zmod_tinfo_line("// Door: Close", ended).has_value());
    CHECK_FALSE(toolchanger_addon::parse_zmod_tinfo_line("ok", ended).has_value());

    // The Offset row closes the block.
    auto offset = toolchanger_addon::parse_zmod_tinfo_line(
        "// Offset: X=0.0000 Y=0.0000 Z=0.061 (0.000)", ended);
    CHECK_FALSE(offset.has_value());
    CHECK(ended);
}

TEST_CASE("A T_INFO answer clears a stale carriage reading at boot", "[toolchanger][zmod][tinfo]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    // Firmware that only recomputes active_tool_id inside its own commands
    // boots with the dock and carriage buttons disagreeing.
    tc.feed(json{{"zmod_color", {{"active_tool_id", -2}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);

    for (int i = 0; i < 4; ++i) {
        ToolChangerTestAccess::feed_zmod_marker(tc, "// T" + std::to_string(i) + ": home");
    }
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Offset: X=0.0000 Y=0.0000 Z=0.0000 (0.000)");
    CHECK(tc.get_current_tool() == -1);
    CHECK(tc.get_system_info().action == AmsAction::IDLE);

    // A stale POSITIVE carriage reading is the case only the block end can
    // clear: the agreeing home rows withdrew the fault above without touching
    // current_tool, and nothing else says the carriage is empty.
    tc.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});
    REQUIRE(tc.get_current_tool() == 2);
    for (int i = 0; i < 4; ++i) {
        ToolChangerTestAccess::feed_zmod_marker(tc, "// T" + std::to_string(i) + ": home");
    }
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Offset: X=0.0000 Y=0.0000 Z=0.0000 (0.000)");
    CHECK(tc.get_current_tool() == -1);

    // And a HEAD row names the carriage tool.
    ToolChangerTestAccess::feed_zmod_marker(tc, "// T2: HEAD");
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Offset: X=0.0000 Y=0.0000 Z=0.0000 (0.000)");
    CHECK(tc.get_current_tool() == 2);
}

TEST_CASE("A T_INFO block that names a HEAD keeps its reading at block end",
          "[toolchanger][zmod][tinfo]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    REQUIRE(tc.get_current_tool() == 1);

    ToolChangerTestAccess::feed_zmod_marker(tc, "// T1: HEAD");
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Offset: X=0.0000 Y=0.0000 Z=0.0000 (0.000)");
    CHECK(tc.get_current_tool() == 1);
}

TEST_CASE("The firmware's per-head filament presence stamps the slot",
          "[toolchanger][zmod][filament]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    REQUIRE(tc.get_system_info().units[0].slots[0].status == SlotStatus::AVAILABLE);

    json frame = full_zmod_color_frame();
    auto& slots = frame["zmod_color"]["slots"];
    slots[0]["hasFilament"] = false;
    slots[1]["hasFilament"] = true;
    tc.feed(frame);

    // By value: get_system_info() returns a copy, and a reference bound into
    // that temporary dangles.
    const auto stamped = tc.get_system_info().units[0].slots;
    CHECK(stamped[0].status == SlotStatus::EMPTY);
    CHECK(stamped[1].status == SlotStatus::AVAILABLE);
    // A head the frame said nothing about keeps its answer.
    CHECK(stamped[2].status == SlotStatus::AVAILABLE);
    CHECK(stamped[3].status == SlotStatus::AVAILABLE);
}

TEST_CASE("The afclite shim's fault flag surfaces and clears", "[toolchanger][zmod][afclite]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::IDLE);

    tc.feed(json{{"zmod_afclite",
                  {{"current_state", "error"}, {"error_state", true}, {"message", "Lane jam"}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);
    auto fault = tc.current_error();
    REQUIRE(fault.has_value());
    CHECK(fault->detail == "Lane jam");

    tc.feed(json{{"zmod_afclite", {{"current_state", "idle"}, {"error_state", false}}}});
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK_FALSE(tc.current_error().has_value());
}

TEST_CASE("An unknown afclite activity word changes nothing", "[toolchanger][zmod][afclite]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::IDLE);

    // "loading" is plausible vocabulary but unverified on this firmware: it is
    // logged, and the action stays whatever the verified sources said.
    tc.feed(json{{"zmod_afclite", {{"current_state", "loading"}, {"error_state", false}}}});
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(tc.get_current_tool() == 1);
}

// No automatic unload: the user cuts the filament at the head and pulls it out.

namespace {

/// Collects the info toasts raised while it lives.
struct InfoToasts {
    std::vector<std::string> seen;
    InfoToasts() {
        helix::ui::set_test_notification_info_hook(
            [this](const std::string& msg) { seen.push_back(msg); });
    }
    ~InfoToasts() {
        helix::ui::set_test_notification_info_hook(nullptr);
    }
};

} // namespace

TEST_CASE("Z-Mod's Creator 5 row has a manual unload", "[toolchanger][zmod][manual_unload]") {
    ToolChangerHelper zmod(4);
    wire_zmod(zmod);
    CHECK(zmod.unload_is_manual());

    ToolChangerHelper plain(4);
    CHECK_FALSE(plain.unload_is_manual());
}

TEST_CASE("The manual-unload notice is raised once per tap and sends nothing",
          "[toolchanger][zmod][manual_unload]") {
    InfoToasts toasts;
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});
    const size_t sent_before = tc.sent().size();

    CHECK(helix::ui::notify_if_filament_op_unavailable(&tc, -1, /*load=*/false));
    CHECK(helix::ui::notify_if_filament_op_unavailable(&tc, -1, /*load=*/false));

    REQUIRE(toasts.seen.size() == 2);
    CHECK(toasts.seen[0] == toasts.seen[1]); // identical text, which the toast stack folds
    CHECK(toasts.seen[0].find("no automatic unload") != std::string::npos);
    CHECK(tc.sent().size() == sent_before);
}

TEST_CASE("A tool changer with an automatic unload gets no notice",
          "[toolchanger][zmod][manual_unload]") {
    InfoToasts toasts;
    ToolChangerHelper tc(4);
    CHECK_FALSE(helix::ui::notify_if_filament_op_unavailable(&tc, -1, /*load=*/false));
    CHECK_FALSE(helix::ui::notify_if_filament_op_unavailable(nullptr, -1, /*load=*/false));
    CHECK(toasts.seen.empty());
}

TEST_CASE("Every filament-unload dispatch stops at the notice on a manual-unload backend",
          "[toolchanger][zmod][manual_unload]") {
    InfoToasts toasts;
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});
    const size_t sent_before = tc.sent().size();

    helix::ui::execute_filament_unload(&tc, 2, /*target_is_loaded=*/true, "[Test]");

    CHECK(toasts.seen.size() == 1);
    CHECK(tc.sent().size() == sent_before);
}

TEST_CASE("A configured Unload macro outranks a manual-unload backend",
          "[toolchanger][zmod][manual_unload][2067]") {
    InfoToasts toasts;
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});
    REQUIRE(helix::ui::notify_if_filament_op_unavailable(&tc, -1, /*load=*/false));
    toasts.seen.clear();

    StandardMacros::instance().set_macro(StandardMacroSlot::UnloadFilament, "MY_UNLOAD");
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::UnloadFilament).get_source() ==
            MacroSource::CONFIGURED);
    CHECK_FALSE(helix::ui::notify_if_filament_op_unavailable(&tc, -1, /*load=*/false));
    CHECK(toasts.seen.empty());
    StandardMacros::instance().set_macro(StandardMacroSlot::UnloadFilament, "");
}

TEST_CASE("An explicit park still unmounts on Z-Mod, and Unload never does",
          "[toolchanger][zmod][manual_unload]") {
    // Park calls the backend directly and is not swallowed by the
    // filament-unload notice; Unload is a filament op and sends nothing.
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    const size_t before = tc.sent().size();
    CHECK_FALSE(tc.unload_filament(1).success());
    CHECK(tc.sent().size() == before);
    REQUIRE(tc.park_active_tool().success());
    CHECK(tc.sent().back() == "_T_OUT");
}

// Load feeds through the afclite shim's CHANGE_TOOL.

TEST_CASE("Each head's feed command names its lane in the AFC that publishes it",
          "[toolchanger][zmod][feed][2033]") {
    // The afclite shim names lanes by extruder; the built-in AFC feeds head n through lane n+1.
    const bool builtin = GENERATE(false, true);
    CAPTURE(builtin);
    const auto feed = toolchanger_addon::resolve_tool_feed(builtin ? zmod_c5_builtin_afc_discovery()
                                                                   : zmod_c5_afclite_discovery());
    REQUIRE(feed.present);
    REQUIRE(feed.head_gcode.size() == 4);
    for (int head = 0; head < 4; ++head) {
        CAPTURE(head);
        CHECK(feed.head_gcode[static_cast<size_t>(head)] ==
              (builtin ? "CHANGE_TOOL LANE=lane" + std::to_string(head + 1)
                       : "CHANGE_TOOL LANE=E" + std::to_string(head)));
    }
}

TEST_CASE("A C5 feed leaves the carriage alone, so a paused print may still load",
          "[toolchanger][zmod][feed]") {
    ToolChangerHelper tc(4);
    wire_zmod_with(tc, zmod_c5_afclite_discovery());
    REQUIRE(tc.traits().load_feeds_filament);
    CHECK_FALSE(helix::print_blocks_filament_op(PrintState::Paused, tc.filament_ops_self_home()));
}

TEST_CASE("Without the afclite shim there is no feed", "[toolchanger][zmod][feed]") {
    CHECK_FALSE(toolchanger_addon::resolve_tool_feed(zmod_c5_discovery()).present);
    CHECK_FALSE(toolchanger_addon::resolve_tool_feed(zmod_ad5x_discovery()).present);
}

TEST_CASE("A lane the shim did not publish is never built", "[toolchanger][zmod][feed]") {
    const auto feed =
        toolchanger_addon::resolve_tool_feed(zmod_c5_afclite_discovery({"E0", "E1", "E3"}));
    REQUIRE(feed.present);
    REQUIRE(feed.head_gcode.size() == 3);
    CHECK(feed.head_gcode[0] == "CHANGE_TOOL LANE=E0");
    CHECK(feed.head_gcode[1] == "CHANGE_TOOL LANE=E1");
    // E3 is published but head 2 is not: nothing for head 2, and head 3 lies
    // past the table.
    CHECK(feed.head_gcode[2].empty());

    ToolChangerHelper tc(4);
    wire_zmod_with(tc, zmod_c5_afclite_discovery({"E0", "E1", "E3"}));
    const size_t sent_before = tc.sent().size();
    CHECK_FALSE(tc.load_filament(2).success());
    CHECK_FALSE(tc.load_filament(3).success());
    CHECK(tc.sent().size() == sent_before);
}

TEST_CASE("Load with the afclite shim sends CHANGE_TOOL for that head's lane",
          "[toolchanger][zmod][feed]") {
    for (int head = 0; head < 4; ++head) {
        CAPTURE(head);
        ToolChangerHelper tc(4);
        wire_zmod_with(tc, zmod_c5_afclite_discovery());
        tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
        REQUIRE(tc.load_filament(head).success());
        REQUIRE(tc.sent().size() == 1);
        CHECK(tc.sent().back() == "CHANGE_TOOL LANE=E" + std::to_string(head));
    }
}

TEST_CASE("The built-in AFC subscribes AFC and its lanes", "[toolchanger][zmod][2033]") {
    const auto objects =
        toolchanger_addon::required_status_objects(zmod_c5_builtin_afc_discovery());
    CHECK(objects == std::vector<std::string>{"zmod_color", "AFC", "AFC_lane lane1",
                                              "AFC_lane lane2", "AFC_lane lane3",
                                              "AFC_lane lane4"});
}

TEST_CASE("The built-in AFC's fault flag reads from AFC", "[toolchanger][zmod][2033]") {
    const auto r = toolchanger_addon::read_afc_state(
        json{{"AFC", {{"current_state", "Loading"}, {"error_state", true}, {"message", "jam"}}}});
    REQUIRE(r.has_value());
    CHECK(r->current_state == "Loading");
    CHECK(r->error_state);
    CHECK(r->message == "jam");
}

TEST_CASE("The built-in AFC's list lane map reads as its tools", "[toolchanger][zmod][2033]") {
    const auto r = toolchanger_addon::read_afc_state(
        json{{"AFC", {{"current_state", "Idle"}, {"lanes", json::array({"lane1"})}}},
             {"AFC_lane lane1", {{"map", json::array({"T0", "T2"})}}}});
    REQUIRE(r.has_value());
    CHECK(r->lane_maps == std::vector<std::string>{"T0,T2"});
}

TEST_CASE("Z-Mod's built-in AFC on a Creator 5 maps tools at the start, not in the file",
          "[toolchanger][zmod][print_start_params][2033]") {
    ToolChangerHelper tc(4);
    tc.set_discovery(zmod_c5_builtin_afc_discovery());

    // Each head as its 1-based slot.
    CHECK(tc.print_start_params({{0, 1}, {2, 0}}) == helix::PrintStartParams{{"tools", "2,,1"}});
    // Native: a pick is stored and carried by Print, and no job rewrite runs.
    CHECK(tc.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
    CHECK(helix::printer::can_write_mapping_table(tc));
    REQUIRE(tc.set_tool_mapping(0, 1).success());
    CHECK(tc.get_tool_mapping().at(0) == 1);
    // Z-Mod has no ASSIGN_TOOL: the pick sends nothing on its own.
    CHECK(tc.sent().empty());
}

TEST_CASE("A Creator 5 map never names a tool or head past its four",
          "[toolchanger][zmod][print_start_params][2033]") {
    ToolChangerHelper tc(4);
    tc.set_discovery(zmod_c5_builtin_afc_discovery());
    // T4 does not exist on four heads, and slot 4 is no head: both left empty.
    CHECK(tc.print_start_params({{0, 0}, {1, 4}, {4, 1}}) ==
          helix::PrintStartParams{{"tools", "1"}});
}

TEST_CASE("A Creator 5 pick the slot table cannot hold reports failure",
          "[toolchanger][zmod][2033]") {
    ToolChangerHelper tc(4);
    tc.set_discovery(zmod_c5_builtin_afc_discovery());
    // Nothing was stored, so the print start must not count it or arm a restore.
    CHECK_FALSE(tc.set_tool_mapping(0, 4).success());
    CHECK(tc.get_tool_mapping().at(0) == 0);
    CHECK(tc.set_tool_mapping(0, 1).success());
    CHECK(tc.get_tool_mapping().at(0) == 1);
}

TEST_CASE("An older Z-Mod Creator 5 keeps the job rewrite and is sent no map",
          "[toolchanger][zmod][print_start_params][2033]") {
    for (const auto& hw : {zmod_c5_afclite_discovery(), zmod_c5_discovery()}) {
        ToolChangerHelper tc(4);
        tc.set_discovery(hw);
        CHECK(tc.print_start_params({{0, 1}}).empty());
        CHECK(tc.get_remap_strategy() == AmsBackend::RemapStrategy::GcodeRewrite);
        CHECK(tc.set_tool_mapping(0, 1).result == AmsResult::NOT_SUPPORTED);
    }
}

TEST_CASE("A Creator 5 whose Moonraker reads tools takes the map with its AFC off",
          "[toolchanger][zmod][print_start_params][2033]") {
    PrinterDiscovery hw = zmod_c5_discovery();
    hw.set_server_takes_print_start_tools(true);
    REQUIRE_FALSE(hw.has_zmod_afc());
    ToolChangerHelper tc(4);
    tc.set_discovery(hw);
    CHECK(tc.print_start_params({{0, 1}, {1, 0}}) == helix::PrintStartParams{{"tools", "2,1"}});
    CHECK(tc.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
}

TEST_CASE("A Creator 5 with the afclite plugin keeps the job rewrite where Moonraker reads tools",
          "[toolchanger][zmod][print_start_params][2033]") {
    PrinterDiscovery hw = zmod_c5_afclite_discovery();
    hw.set_server_takes_print_start_tools(true);
    REQUIRE(helix::print_start::takes_tool_slots(hw));
    ToolChangerHelper tc(4);
    tc.set_discovery(hw);
    CHECK(tc.print_start_params({{0, 1}}).empty());
    CHECK(tc.get_remap_strategy() == AmsBackend::RemapStrategy::GcodeRewrite);
}

TEST_CASE("A klipper-toolchanger machine starts the print with its filename alone",
          "[toolchanger][print_start_params][2033]") {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1"}));
    AmsBackendToolChanger backend(nullptr, nullptr);
    backend.set_discovery(hw);
    CHECK(backend.print_start_params({{0, 1}}).empty());
}

TEST_CASE("The built-in AFC leaves lane picking to the print start", "[toolchanger][zmod][2033]") {
    CHECK_FALSE(toolchanger_addon::firmware_picks_lanes_at_print(zmod_c5_builtin_afc_discovery()));
    CHECK(toolchanger_addon::firmware_picks_lanes_at_print(zmod_c5_afclite_discovery()));
}

TEST_CASE("Load on Z-Mod without the shim refuses and mounts nothing",
          "[toolchanger][zmod][feed]") {
    ToolChangerHelper tc(4);
    wire_zmod_with(tc, zmod_c5_discovery());
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    const size_t sent_before = tc.sent().size();
    const AmsError err = tc.load_filament(2);
    CHECK_FALSE(err.success());
    CHECK_FALSE(err.user_msg.empty());
    CHECK(tc.sent().size() == sent_before);
    CHECK_FALSE(tc.load_feeds_filament());
    CHECK(tc.head_filament_ops(2).load == helix::FilamentOpSupport::Manual);
}

TEST_CASE("A feed is no select-slot action: mounting is the toolhead tap",
          "[toolchanger][zmod][feed]") {
    ToolChangerHelper tc(4);
    wire_zmod_with(tc, zmod_c5_afclite_discovery());
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    CHECK_FALSE(tc.supports_gate_select());
    CHECK(tc.head_filament_ops(2).load == helix::FilamentOpSupport::Automatic);
    // The Creator 5 cuts to unload, with or without the shim.
    CHECK(tc.head_filament_ops(2).unload == helix::FilamentOpSupport::Manual);
}

TEST_CASE("Mounting with change_tool is untouched by the feed", "[toolchanger][zmod][feed]") {
    ToolChangerHelper tc(4);
    wire_zmod_with(tc, zmod_c5_afclite_discovery());
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    REQUIRE(tc.change_tool(1).success());
    CHECK(tc.sent().back() == "_T_IN T=1");
}

TEST_CASE("A klipper-toolchanger machine with no feed never mounts on Load or Unload",
          "[toolchanger][zmod][feed]") {
    ToolChangerHelper tc(4);
    CHECK_FALSE(tc.load_feeds_filament());
    CHECK_FALSE(tc.supports_gate_select());
    CHECK_FALSE(tc.supports_auto_heat_on_load());
    const auto ops = tc.head_filament_ops(1);
    CHECK(ops.load == helix::FilamentOpSupport::Manual);
    CHECK(ops.unload == helix::FilamentOpSupport::Manual);
    CHECK(ops.load_reason == ops.unload_reason);
    const size_t sent_before = tc.sent().size();
    CHECK_FALSE(tc.load_filament(1).success());
    CHECK_FALSE(tc.unload_filament(1).success());
    CHECK(tc.sent().size() == sent_before);
}

TEST_CASE("Load plans as a feed on a head that is already mounted, only with the shim",
          "[toolchanger][zmod][feed]") {
    ToolChangerHelper with_shim(4);
    wire_zmod_with(with_shim, zmod_c5_afclite_discovery());
    with_shim.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});

    AmsSystemInfo info;
    auto caps = helix::ui::read_backend_caps(&with_shim, info, 2);
    REQUIRE(info.current_slot == 2);
    auto plan = helix::ui::plan_load(info, caps, 2, false, false);
    CHECK(plan.tier == helix::ui::FilamentTier::AmsBackend);
    CHECK(plan.ams_call == helix::ui::AmsCall::Load);
    CHECK(plan.ams_arg == 2);

    // A different head is fed too, not swapped in.
    caps = helix::ui::read_backend_caps(&with_shim, info, 1);
    plan = helix::ui::plan_load(info, caps, 1, false, false);
    CHECK(plan.ams_call == helix::ui::AmsCall::Load);
}

TEST_CASE("Load stays enabled on a loaded head only when Load is a feed",
          "[toolchanger][zmod][feed]") {
    helix::ui::OpButtonState state;
    state.slot_is_loaded = true;
    CHECK(helix::ui::compute_op_button_gating(state).load_disabled);

    state.load_feeds_filament = true;
    CHECK_FALSE(helix::ui::compute_op_button_gating(state).load_disabled);

    // Busy and printing refusals hold either way.
    state.system_busy = true;
    CHECK(helix::ui::compute_op_button_gating(state).load_disabled);
    state.system_busy = false;
    state.print_blocks_op = true;
    CHECK(helix::ui::compute_op_button_gating(state).load_disabled);
}

TEST_CASE("The UI does not preheat for a Z-Mod feed", "[toolchanger][zmod][feed]") {
    ToolChangerHelper with_shim(4);
    wire_zmod_with(with_shim, zmod_c5_afclite_discovery());
    ToolChangerHelper plain(4);

    helix::ui::FilamentOpPlan load;
    load.tier = helix::ui::FilamentTier::AmsBackend;
    load.ams_call = helix::ui::AmsCall::Load;
    load.ams_arg = 1;

    CHECK(helix::ui::preheat_skip_reason(load, StandardMacroSlot::LoadFilament, &with_shim) ==
          helix::ui::PreheatSkip::BackendSelfHeats);
    CHECK(helix::ui::preheat_skip_reason(load, StandardMacroSlot::LoadFilament, &plain) ==
          helix::ui::PreheatSkip::None);
}

TEST_CASE("Unload stays manual when Load is a feed", "[toolchanger][zmod][feed][manual_unload]") {
    ToolChangerHelper tc(4);
    wire_zmod_with(tc, zmod_c5_afclite_discovery());
    CHECK(tc.unload_is_manual());
}

TEST_CASE("A rejected Z-Mod swap ends: its markers never say idle",
          "[toolchanger][zmod][dispatch]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    struct RestoreStepOperation {
        ~RestoreStepOperation() {
            AmsState::instance().set_active_step_operation(StepOperationType::LOAD_SWAP);
        }
    } restore_step_operation;

    REQUIRE(tc.change_tool(2).success());
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Unload attempt for T1: 1 of 5...");
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T2: 1 of 5...");
    REQUIRE(tc.get_current_action() == AmsAction::SELECTING);
    tc.reject_last_send(MoonrakerErrorType::JSON_RPC_ERROR, "Grab failed");
    CHECK(tc.get_current_action() == AmsAction::IDLE);
    CHECK_FALSE(tc.get_system_info().is_busy());
}

// Lines are verbatim from zmod_color.py cmd_T_CALIBRATE_EXTRUDERS (Z-Mod 1.7.5,
// read off a Creator 5 Pro), with the respond_info framing the wire adds.
TEST_CASE("Z-Mod's extruder calibration lines classify into steps",
          "[toolchanger][zmod][calibration]") {
    using Kind = toolchanger_addon::ChangerCalibrationStep::Kind;

    auto station_start = toolchanger_addon::parse_changer_calibration_line("// [CALIB] TS: ...");
    REQUIRE(station_start.has_value());
    CHECK(station_start->kind == Kind::Started);
    CHECK(station_start->station);

    auto station = toolchanger_addon::parse_changer_calibration_line(
        "// [CALIB] TS: X=120.1234 Y=-3.5000 Z=2.0010");
    REQUIRE(station.has_value());
    CHECK(station->kind == Kind::Measured);
    CHECK(station->station);
    CHECK(station->x_um == 120123);
    CHECK(station->y_um == -3500);
    CHECK(station->z_um == 2001);

    auto started = toolchanger_addon::parse_changer_calibration_line("// [CALIB] T2: ...");
    REQUIRE(started.has_value());
    CHECK(started->kind == Kind::Started);
    CHECK(started->tool == 2);
    CHECK_FALSE(started->station);

    auto measured = toolchanger_addon::parse_changer_calibration_line(
        "// [CALIB] T3: X=0.250000 Y=-0.125000 Z=0.040000");
    REQUIRE(measured.has_value());
    CHECK(measured->kind == Kind::Measured);
    CHECK(measured->tool == 3);
    CHECK(measured->x_um == 250);
    CHECK(measured->y_um == -125);
    CHECK(measured->z_um == 40);

    auto skipped = toolchanger_addon::parse_changer_calibration_line(
        "// [CALIB] T1: Skipped (parameter T1=0)");
    REQUIRE(skipped.has_value());
    CHECK(skipped->kind == Kind::Skipped);
    CHECK(skipped->tool == 1);

    // The Russian build words it "Пропущен (параметр T0=0)".
    auto ru = toolchanger_addon::parse_changer_calibration_line(
        "// [CALIB] T0: Пропущен (параметр T0=0)");
    REQUIRE(ru.has_value());
    CHECK(ru->kind == Kind::Skipped);
    CHECK(ru->tool == 0);

    auto done = toolchanger_addon::parse_changer_calibration_line("// Calibration complete.");
    REQUIRE(done.has_value());
    CHECK(done->kind == Kind::Complete);

    // The closing summary repeats every head's stored position as plain
    // "// T<n>: X=" lines, T3 last; other console chatter says nothing about a step.
    auto stored = toolchanger_addon::parse_changer_calibration_line(
        "// T0: X=0.250000 Y=-0.125000 Z=0.040000");
    REQUIRE(stored.has_value());
    CHECK(stored->kind == Kind::Stored);
    CHECK(stored->tool == 0);
    CHECK(stored->x_um == 250);
    CHECK(stored->y_um == -125);
    CHECK(stored->z_um == 40);
    CHECK_FALSE(stored->closes_summary);
    auto last = toolchanger_addon::parse_changer_calibration_line(
        "// T3: X=1.000000 Y=2.000000 Z=3.000000");
    REQUIRE(last.has_value());
    CHECK(last->closes_summary);
    CHECK_FALSE(toolchanger_addon::parse_changer_calibration_line(
        "// T4: X=1.000000 Y=2.000000 Z=3.000000"));
    CHECK_FALSE(toolchanger_addon::parse_changer_calibration_line("// T1: HEAD"));
    // Shaped like a summary line but not readable: still one, with the axis left empty.
    auto unreadable =
        toolchanger_addon::parse_changer_calibration_line("// T1: X=1.000000 Y=2.000000");
    REQUIRE(unreadable.has_value());
    CHECK(unreadable->kind == Kind::Stored);
    CHECK_FALSE(unreadable->z_um.has_value());
    CHECK_FALSE(
        toolchanger_addon::parse_changer_calibration_line("// Grab attempt for T0: 1 of 5..."));
    CHECK_FALSE(toolchanger_addon::parse_changer_calibration_line("// [CALIB] garbage"));
}

TEST_CASE("Z-Mod calibration console lines reach the progress sink",
          "[toolchanger][zmod][calibration]") {
    namespace cal = helix::tool_offset_calibration;
    std::vector<cal::ProgressEvent> heard;
    cal::set_progress_sink([&heard](const cal::ProgressEvent& e) { heard.push_back(e); });

    // The pre-filter lets progress lines through and nothing else.
    CHECK(cal::is_progress_line("// [CALIB] T0: ..."));
    CHECK(cal::is_progress_line("// Calibration complete."));
    CHECK_FALSE(cal::is_progress_line("// echo: ok"));

    // The completion sentence is untagged, so only a run in progress owns it.
    CHECK_FALSE(cal::report_progress_line("// Calibration complete."));
    cal::report_progress_line("// [CALIB] T3: X=0.250000 Y=-0.125000 Z=0.040000");
    cal::report_progress_line("// [CALIB] T1: Skipped (parameter T1=0)");
    CHECK(cal::report_progress_line("// Calibration complete."));
    CHECK_FALSE(cal::report_progress_line("// Calibration complete."));
    cal::report_progress_line("// echo: ok");
    cal::set_progress_sink(nullptr);

    REQUIRE(heard.size() == 3);
    CHECK(heard[0].kind == cal::ProgressEvent::Kind::Measured);
    CHECK(heard[0].tool == 3);
    CHECK(heard[0].z_um == 40);
    CHECK(heard[1].kind == cal::ProgressEvent::Kind::Skipped);
    CHECK(heard[2].kind == cal::ProgressEvent::Kind::Complete);
}

TEST_CASE("Z-Mod's Russian completion sentence and garbled coordinates",
          "[toolchanger][zmod][calibration]") {
    using Kind = toolchanger_addon::ChangerCalibrationStep::Kind;
    auto done = toolchanger_addon::parse_changer_calibration_line("// Калибровка завершена.");
    REQUIRE(done.has_value());
    CHECK(done->kind == Kind::Complete);

    CHECK_FALSE(toolchanger_addon::parse_changer_calibration_line(
        "// [CALIB] T0: X=nan Y=0.000000 Z=0.000000"));
    CHECK_FALSE(toolchanger_addon::parse_changer_calibration_line(
        "// [CALIB] T0: X=1e30 Y=0.000000 Z=0.000000"));
}

TEST_CASE("A Z-Mod calibration run that went quiet or ended no longer owns the completion line",
          "[toolchanger][zmod][calibration]") {
    namespace cal = helix::tool_offset_calibration;
    using Clock = std::chrono::steady_clock;
    cal::set_progress_sink(nullptr);
    const Clock::time_point start{};

    // Silent past the idle bound: aborted, so the sentence is not a completion.
    CHECK(cal::report_progress_line("// [CALIB] TS: ...", start));
    CHECK_FALSE(
        cal::report_progress_line("// Calibration complete.", start + std::chrono::minutes(16)));

    // A line inside the bound keeps the run alive.
    CHECK(cal::report_progress_line("// [CALIB] T0: ...", start));
    CHECK(cal::report_progress_line("// [CALIB] T1: ...", start + std::chrono::minutes(10)));
    CHECK(cal::report_progress_line("// Calibration complete.", start + std::chrono::minutes(20)));

    // Stopping the backend ends the run.
    CHECK(cal::report_progress_line("// [CALIB] T0: ...", start));
    cal::end_progress_run();
    CHECK_FALSE(cal::report_progress_line("// Calibration complete.", start));
    // The ended run's Ended event is posted to the main thread; run it here.
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

namespace {

/// Every console line of a checked-in Z-Mod transcript, comments and blanks left out.
std::vector<std::string> zmod_console_fixture(const std::string& name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/" : "tests/fixtures/";
    std::ifstream file(dir + name);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.front() != '#') {
            lines.push_back(line);
        }
    }
    return lines;
}

} // namespace

TEST_CASE("A finished Z-Mod calibration reports every head's offset from the stored summary",
          "[toolchanger][zmod][calibration]") {
    namespace cal = helix::tool_offset_calibration;
    cal::end_progress_run();
    std::vector<cal::ProgressEvent> results;
    cal::set_progress_sink([&results](const cal::ProgressEvent& e) {
        if (e.kind == cal::ProgressEvent::Kind::Results) {
            results.push_back(e);
        }
    });
    struct QuietAfter {
        ~QuietAfter() {
            cal::set_progress_sink(nullptr);
            cal::end_progress_run();
        }
    } quiet_after;

    const auto lines = zmod_console_fixture("c5_zmod_calibrate_extruders_console.txt");
    REQUIRE(lines.size() > 4);
    for (const std::string& line : lines) {
        cal::report_progress_line(line);
    }

    // One alert's worth, from the last summary line: T2 was left out of the run
    // and keeps the position extruder.json already held.
    REQUIRE(results.size() == 1);
    const auto& offsets = results[0].offsets;
    REQUIRE(offsets.size() == 4);
    struct Expected {
        int tool, x, y, z;
        bool skipped;
    };
    const Expected expected[] = {
        {0, 0, 0, 0, false},
        {1, 73, -444, -158, false},
        {2, 111, -349, -190, true},
        {3, 243, -445, 1, false},
    };
    for (size_t i = 0; i < offsets.size(); ++i) {
        INFO("head " << i);
        CHECK(offsets[i].tool == expected[i].tool);
        CHECK(offsets[i].x_um == expected[i].x);
        CHECK(offsets[i].y_um == expected[i].y);
        CHECK(offsets[i].z_um == expected[i].z);
        CHECK(offsets[i].skipped == expected[i].skipped);
    }
}

TEST_CASE("Z-Mod's stored summary counts only right after a completed run",
          "[toolchanger][zmod][calibration]") {
    namespace cal = helix::tool_offset_calibration;
    using Clock = std::chrono::steady_clock;
    cal::end_progress_run();
    int results = 0;
    cal::set_progress_sink([&results](const cal::ProgressEvent& e) {
        if (e.kind == cal::ProgressEvent::Kind::Results) {
            ++results;
        }
    });
    struct QuietAfter {
        ~QuietAfter() {
            cal::set_progress_sink(nullptr);
            cal::end_progress_run();
        }
    } quiet_after;
    const Clock::time_point start{};
    const auto summary = [](Clock::time_point at) {
        bool all = true;
        for (int t = 0; t < 4; ++t) {
            all = cal::report_progress_line(
                      "// T" + std::to_string(t) + ": X=1.000000 Y=2.000000 Z=3.000000", at) &&
                  all;
        }
        return all;
    };

    // No run: the lines are someone else's.
    CHECK(cal::is_progress_line("// T0: X=1.000000 Y=2.000000 Z=3.000000"));
    CHECK_FALSE(summary(start));

    // Long after the completion sentence: no longer this run's summary.
    cal::report_progress_line("// [CALIB] T0: ...", start);
    REQUIRE(cal::report_progress_line("// Calibration complete.", start));
    CHECK_FALSE(summary(start + std::chrono::minutes(1)));

    // A run that ended before its summary arrived reports nothing.
    cal::report_progress_line("// [CALIB] T0: ...", start);
    REQUIRE(cal::report_progress_line("// Calibration complete.", start));
    cal::end_progress_run();
    CHECK_FALSE(summary(start));
    CHECK(results == 0);

    // A garbled line leaves a head out: nothing is shown rather than a partial table.
    cal::report_progress_line("// [CALIB] T0: ...", start);
    REQUIRE(cal::report_progress_line("// Calibration complete.", start));
    cal::report_progress_line("// T0: X=1.000000 Y=2.000000 Z=3.000000", start);
    cal::report_progress_line("// T1: X=1.000000 Y=2.000000 Z=3.000000", start);
    CHECK(cal::report_progress_line("// T2: X=nan Y=2.000000 Z=3.000000", start));
    CHECK_FALSE(cal::report_progress_line("// T3: X=1.000000 Y=2.000000 Z=3.000000", start));
    CHECK(results == 0);

    // Right after completion it is, once.
    cal::report_progress_line("// [CALIB] T0: ...", start);
    REQUIRE(cal::report_progress_line("// Calibration complete.", start));
    CHECK(summary(start + std::chrono::seconds(1)));
    CHECK(results == 1);
    CHECK_FALSE(summary(start + std::chrono::seconds(2)));
    CHECK(results == 1);
}

TEST_CASE("Z-Mod's stored summary gives offsets only when every head is there once",
          "[toolchanger][zmod][calibration]") {
    using Step = toolchanger_addon::ChangerCalibrationStep;
    const auto stored = [](int tool, int x, int y, int z) {
        Step s;
        s.kind = Step::Kind::Stored;
        s.tool = tool;
        s.x_um = x;
        s.y_um = y;
        s.z_um = z;
        return s;
    };
    std::vector<Step> lines = {stored(1, 1100, 2200, 300), stored(0, 1000, 2000, 500),
                               stored(2, 900, 2000, 500), stored(3, 1000, 1500, 450)};
    const auto offsets = toolchanger_addon::changer_calibration_offsets(lines);
    REQUIRE(offsets.has_value());
    REQUIRE(offsets->size() == 4);
    CHECK((*offsets)[0].tool == 0);
    CHECK((*offsets)[0].x_um == 0);
    CHECK((*offsets)[0].reference);
    CHECK_FALSE((*offsets)[1].reference);
    CHECK((*offsets)[1].tool == 1);
    CHECK((*offsets)[1].x_um == 100);
    CHECK((*offsets)[1].y_um == 200);
    CHECK((*offsets)[1].z_um == -200);
    CHECK((*offsets)[3].y_um == -500);

    auto missing = lines;
    missing.pop_back();
    CHECK_FALSE(toolchanger_addon::changer_calibration_offsets(missing).has_value());
    auto twice = lines;
    twice.push_back(stored(2, 0, 0, 0));
    CHECK_FALSE(toolchanger_addon::changer_calibration_offsets(twice).has_value());
}

namespace {

/// Every Results event a sink hears, until it goes out of scope.
struct ResultsCapture {
    std::vector<helix::tool_offset_calibration::ProgressEvent> results;
    ResultsCapture() {
        namespace cal = helix::tool_offset_calibration;
        cal::end_progress_run();
        cal::set_progress_sink([this](const cal::ProgressEvent& e) {
            if (e.kind == cal::ProgressEvent::Kind::Results) {
                results.push_back(e);
            }
        });
    }
    ~ResultsCapture() {
        namespace cal = helix::tool_offset_calibration;
        cal::set_progress_sink(nullptr);
        cal::end_progress_run();
        // Ending a run posts its Ended event to the main thread; run it here, with
        // no sink left to hear it, so nothing this case queued outlives it.
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    ResultsCapture(const ResultsCapture&) = delete;
    ResultsCapture& operator=(const ResultsCapture&) = delete;
};

void report_lines(std::initializer_list<const char*> lines) {
    for (const char* line : lines) {
        helix::tool_offset_calibration::report_progress_line(line);
    }
}

} // namespace

TEST_CASE("A Z-Mod run seen only in part marks no head as kept from before",
          "[toolchanger][zmod][calibration]") {
    namespace cal = helix::tool_offset_calibration;
    ResultsCapture capture;

    // The connection drops after T0 and T1 report; the run carries on and the
    // screen sees only its second half.
    report_lines({"// [CALIB] TS: ...", "// [CALIB] T0: ...",
                  "// [CALIB] T0: X=14.816852 Y=213.866394 Z=1.751736", "// [CALIB] T1: ...",
                  "// [CALIB] T1: X=14.890363 Y=213.422256 Z=1.594444"});
    cal::end_progress_run();
    report_lines({"// [CALIB] T2: Skipped (parameter T2=0)", "// [CALIB] T3: ...",
                  "// [CALIB] T3: X=15.059766 Y=213.420853 Z=1.753472", "// Calibration complete.",
                  "// T0: X=14.816852 Y=213.866394 Z=1.751736",
                  "// T1: X=14.890363 Y=213.422256 Z=1.594444",
                  "// T2: X=14.928038 Y=213.516876 Z=1.562153",
                  "// T3: X=15.059766 Y=213.420853 Z=1.753472"});

    REQUIRE(capture.results.size() == 1);
    const auto& offsets = capture.results[0].offsets;
    REQUIRE(offsets.size() == 4);
    // Only the head the run said it skipped is kept from before; T0 and T1,
    // whose measurements the screen missed, carry no such mark.
    CHECK_FALSE(offsets[0].skipped);
    CHECK_FALSE(offsets[1].skipped);
    CHECK(offsets[2].skipped);
    CHECK_FALSE(offsets[3].skipped);
}

TEST_CASE("A skipped T0 is still the reference, and says it was skipped",
          "[toolchanger][zmod][calibration]") {
    ResultsCapture capture;
    report_lines(
        {"// [CALIB] TS: ...", "// [CALIB] T0: Skipped (parameter T0=0)",
         "// [CALIB] T1: X=1.100000 Y=2.000000 Z=3.000000", "// Calibration complete.",
         "// T0: X=1.000000 Y=2.000000 Z=3.000000", "// T1: X=1.100000 Y=2.000000 Z=3.000000",
         "// T2: X=1.200000 Y=2.000000 Z=3.000000", "// T3: X=1.300000 Y=2.000000 Z=3.000000"});
    REQUIRE(capture.results.size() == 1);
    const auto& offsets = capture.results[0].offsets;
    REQUIRE(offsets.size() == 4);
    CHECK(offsets[0].reference);
    CHECK(offsets[0].skipped);
    CHECK_FALSE(offsets[1].skipped);
}

TEST_CASE("A Z-Mod summary with a garbled line is not completed by a later look-alike",
          "[toolchanger][zmod][calibration]") {
    ResultsCapture capture;
    report_lines({"// [CALIB] TS: ...", "// [CALIB] T0: X=1.000000 Y=2.000000 Z=3.000000",
                  "// Calibration complete.", "// T0: X=1.000000 Y=2.000000 Z=3.000000",
                  "// T1: X=1.100000 Y=2.000000 Z=3.000000",
                  "// T2: X=1.200000 Y=2.000000 Z=3.000000", "// T3: X=nan Y=2.000000 Z=3.000000",
                  "// T3: X=9.000000 Y=9.000000 Z=9.000000"});
    CHECK(capture.results.empty());
}

TEST_CASE("A Z-Mod summary out of order, or cut into by another line, shows nothing",
          "[toolchanger][zmod][calibration]") {
    ResultsCapture capture;
    report_lines(
        {"// [CALIB] TS: ...", "// Calibration complete.",
         "// T0: X=1.000000 Y=2.000000 Z=3.000000", "// T2: X=1.000000 Y=2.000000 Z=3.000000",
         "// T1: X=1.000000 Y=2.000000 Z=3.000000", "// T3: X=1.000000 Y=2.000000 Z=3.000000"});
    CHECK(capture.results.empty());

    report_lines({"// [CALIB] TS: ...", "// Calibration complete.",
                  "// T0: X=1.000000 Y=2.000000 Z=3.000000",
                  "// T1: X=1.000000 Y=2.000000 Z=3.000000", "// _T_IN T=1",
                  "// T2: X=1.000000 Y=2.000000 Z=3.000000",
                  "// T3: X=1.000000 Y=2.000000 Z=3.000000"});
    CHECK(capture.results.empty());
}

TEST_CASE("A Z-Mod calibration line is progress for the run, never a swap marker",
          "[toolchanger][zmod][calibration]") {
    namespace cal = helix::tool_offset_calibration;
    cal::end_progress_run();
    std::vector<cal::ProgressEvent> heard;
    cal::set_progress_sink([&heard](const cal::ProgressEvent& e) { heard.push_back(e); });
    struct QuietAfter {
        ~QuietAfter() {
            cal::set_progress_sink(nullptr);
            cal::end_progress_run();
        }
    } quiet_after;

    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    REQUIRE(tc.get_current_tool() == 1);
    const std::string word_before = ToolChangerTestAccess::last_operation_word(tc);
    const auto action_before = tc.get_current_action();

    // One line that is both: a calibration step whose narration carries a
    // swap token. Read as a marker, it opens a pick.
    ToolChangerTestAccess::feed_zmod_marker(tc, "// [CALIB] T2: Grab attempt for T3 ...");

    REQUIRE(heard.size() == 1);
    CHECK(heard[0].kind == cal::ProgressEvent::Kind::Started);
    CHECK(heard[0].tool == 2);
    // The run is live from that line on, so its completion sentence is a step.
    CHECK(cal::report_progress_line("// Calibration complete."));
    // The line says which tool is being measured, not which is on the carriage,
    // and it opens no pick.
    CHECK(tc.get_current_tool() == 1);
    CHECK(ToolChangerTestAccess::last_operation_word(tc) == word_before);
    CHECK(tc.get_current_action() == action_before);

    // The token alone does latch a pick, so the marker path is live here.
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T3");
    CHECK(ToolChangerTestAccess::last_operation_word(tc) == "picking");
}
