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
using helix::test::wire_zmod_with;
using helix::test::zmod_c5_afclite_discovery;
using helix::test::zmod_c5_discovery;

namespace {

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

} // namespace

TEST_CASE("The backend follows the Z-Mod carriage and its dock sensor fault",
          "[toolchanger][zmod]") {
    // Z-Mod publishes no phase word and no toolchanger status, so only the
    // carriage reading can raise or clear the fault.
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    for (int tool : {1, -1}) {
        tc.feed(json{{"zmod_color", {{"active_tool_id", tool}}}});
        CHECK(tc.get_current_tool() == tool);
    }
    tc.feed(json{{"zmod_color", {{"active_tool_id", -2}}}});
    REQUIRE(tc.get_system_info().action == AmsAction::ERROR);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
    CHECK(tc.get_current_tool() == 1);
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

TEST_CASE("A Z-Mod edit sends the firmware a CHANGE_ZCOLOR only for a new colour or material",
          "[toolchanger][zmod][material][write]") {
    struct Row {
        const char* name;
        int slot;
        std::optional<uint32_t> rgb;
        std::optional<std::string> material;
        std::optional<std::string> brand;
        bool slots_only_frame; // a frame without palette or types first
        const char* sent;      // null: nothing
    };
    const Row rows[] = {
        {"colour outside the palette", 0, 0xE01010, std::nullopt, std::nullopt, false,
         "CHANGE_ZCOLOR SLOT=1 HEX=F72224 TYPE=PLA SILENT=1"},
        {"material outside the types", 1, std::nullopt, "PETG-CF", std::nullopt, false,
         "CHANGE_ZCOLOR SLOT=2 HEX=0ACC38 TYPE=PETG SILENT=1"},
        {"neither changes", 0, std::nullopt, std::nullopt, "Polymaker", false, nullptr},
        {"palette and types stay latched", 0, 0xE01010, std::nullopt, std::nullopt, true,
         "CHANGE_ZCOLOR SLOT=1 HEX=F72224 TYPE=PLA SILENT=1"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::ams::reset_lane_sources();
        ToolChangerHelper tc(4);
        wire_zmod(tc);
        wire_material_source(tc);
        tc.feed(full_zmod_color_frame());
        if (row.slots_only_frame) {
            json slots_only = full_zmod_color_frame();
            slots_only["zmod_color"].erase("palette");
            slots_only["zmod_color"].erase("valid_types");
            tc.feed(slots_only);
            auto types = tc.get_supported_materials();
            REQUIRE(types.has_value());
            CHECK(*types == std::vector<std::string>{"PLA", "PETG", "ABS"});
        }

        tc.update_slot_weight(row.slot, 500.0f, 1000.0f, true);
        const SlotInfo before = tc.get_system_info().units[0].slots[static_cast<size_t>(row.slot)];
        SlotInfo info = edited(tc, row.slot, row.rgb, row.material);
        info.brand = row.brand.value_or("Elegoo");
        REQUIRE(tc.commit_user_edit(row.slot, before, info).success());
        if (row.sent) {
            REQUIRE_FALSE(tc.sent().empty());
            CHECK(tc.sent().back() == row.sent);

            // Refused: the head and its record go back to what they were, less what a
            // print used meanwhile.
            tc.update_slot_weight(row.slot, 495.0f, 1000.0f, true);
            tc.reject_last_send(MoonrakerErrorType::JSON_RPC_ERROR, "refused");
            const SlotInfo after =
                tc.get_system_info().units[0].slots[static_cast<size_t>(row.slot)];
            CHECK(after.color_rgb == before.color_rgb);
            CHECK(after.material == before.material);
            CHECK(after.brand == before.brand);
            CHECK(after.remaining_weight_g == 495.0f);
            const auto record = ToolChangerTestAccess::get_override(tc, row.slot);
            CHECK((!record || record->brand.empty()));
            CHECK((!record || record->remaining_weight_g == 495.0f));
        } else {
            CHECK(zcolor_sends(tc) == 0);
        }
    }
}

TEST_CASE("Refused edits of one head are undone past each other",
          "[toolchanger][zmod][material][write]") {
    helix::ams::reset_lane_sources();
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    wire_material_source(tc);
    tc.feed(full_zmod_color_frame());
    const auto head = [&tc] { return tc.get_system_info().units[0].slots[0]; };
    const auto edit = [&](std::optional<uint32_t> rgb, const std::string& brand) {
        SlotInfo info = edited(tc, 0, rgb, std::nullopt);
        info.brand = brand;
        REQUIRE(tc.commit_user_edit(0, head(), info).success());
    };
    const SlotInfo before = head();
    const auto refuse = [&tc](size_t send) {
        tc.reject_send(send, MoonrakerErrorType::JSON_RPC_ERROR, "refused");
    };

    edit(0xE01010, "Elegoo");
    SECTION("a later edit that sent nothing keeps only what it changed") {
        edit(std::nullopt, "Polymaker");
        refuse(0);
        CHECK(head().color_rgb == before.color_rgb);
        CHECK(head().brand == "Polymaker");
        CHECK(ToolChangerTestAccess::get_override(tc, 0)->brand == "Polymaker");
    }
    SECTION("three edits, all refused") {
        edit(0x0ACC38, "Polymaker");
        edit(0x161616, "Sunlu");
        refuse(0);
        CHECK(head().brand == "Sunlu");
        refuse(1);
        refuse(2);
        CHECK(head().color_rgb == before.color_rgb);
        CHECK(head().brand == before.brand);
        const auto record = ToolChangerTestAccess::get_override(tc, 0);
        CHECK((!record || record->brand == before.brand));
    }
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

TEST_CASE("Z-Mod's COLOR dialog buttons leave the changer idle", "[toolchanger][zmod][steps]") {
    // The buttons name `_T_IN_ZCOLOR` as their gcode; showing one starts no swap.
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", -1}}}});
    REQUIRE_FALSE(tc.get_system_info().is_busy());
    ToolChangerTestAccess::feed_zmod_marker(
        tc, "// action:prompt_button Grab|_T_IN_ZCOLOR SLOT=1 NAPR=0 HIDE=1|primary");
    CHECK_FALSE(tc.get_system_info().is_busy());
    CHECK(tc.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("Z-Mod's markers light the swap step bar", "[toolchanger][zmod][steps]") {
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 1}}}});
    CHECK(tc.get_system_info().operation_phase < 0); // at rest there is no step

    ToolChangerTestAccess::feed_zmod_marker(tc, "// Unload attempt for T1: 1 of 5...");
    CHECK(tc.get_system_info().action == AmsAction::UNLOADING);
    REQUIRE(tc.get_system_info().operation_phase == 0); // docking opens a swap
    ToolChangerTestAccess::feed_zmod_marker(tc, "// Grab attempt for T2: 1 of 5...");
    CHECK(tc.get_system_info().action == AmsAction::SELECTING);
    CHECK(tc.get_system_info().operation_phase == 1); // Pick up tool
    // Markers are a phase source; the carriage reading is zmod_color's alone.
    CHECK(tc.get_current_tool() == 1);
}

TEST_CASE("T_INFO rows classify into dock and carriage facts", "[toolchanger][zmod][tinfo]") {
    bool ended = true;
    auto both = toolchanger_addon::parse_zmod_tinfo_line("// T2: ERROR (both)", ended);
    REQUIRE(both.has_value());
    CHECK(both->sensor_error);
    CHECK_FALSE(ended);
    // An undefined state says nothing for that tool, and neither do other lines.
    CHECK_FALSE(toolchanger_addon::parse_zmod_tinfo_line("// T3: ?", ended).has_value());
    CHECK_FALSE(toolchanger_addon::parse_zmod_tinfo_line("// Door: Close", ended).has_value());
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

TEST_CASE("Every filament unload on a manual-unload backend raises the notice and sends nothing",
          "[toolchanger][zmod][manual_unload]") {
    InfoToasts toasts;
    ToolChangerHelper tc(4);
    wire_zmod(tc);
    tc.feed(json{{"zmod_color", {{"active_tool_id", 2}}}});
    const size_t sent_before = tc.sent().size();

    CHECK(helix::ui::notify_if_filament_op_unavailable(&tc, -1, /*load=*/false));
    CHECK(helix::ui::notify_if_filament_op_unavailable(&tc, -1, /*load=*/false));
    helix::ui::execute_filament_unload(&tc, 2, /*target_is_loaded=*/true, "[Test]");

    REQUIRE(toasts.seen.size() == 3);
    CHECK(toasts.seen[0] == toasts.seen[1]); // identical text, which the toast stack folds
    CHECK(toasts.seen[0].find("no automatic unload") != std::string::npos);
    CHECK(tc.sent().size() == sent_before);

    // A changer with an automatic unload gets no notice.
    ToolChangerHelper plain(4);
    CHECK_FALSE(helix::ui::notify_if_filament_op_unavailable(&plain, -1, /*load=*/false));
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
    CHECK_FALSE(
        helix::print_blocks_filament_op(PrintState::Paused, tc.paused_refuses_filament_ops()));
}

TEST_CASE("The built-in AFC subscribes AFC and reads its fault flag and lane map",
          "[toolchanger][zmod][2033]") {
    CHECK(toolchanger_addon::required_status_objects(zmod_c5_builtin_afc_discovery()) ==
          std::vector<std::string>{"zmod_color", "AFC", "AFC_lane lane1", "AFC_lane lane2",
                                   "AFC_lane lane3", "AFC_lane lane4"});
    const auto r = toolchanger_addon::read_afc_state(
        json{{"AFC",
              {{"current_state", "Loading"},
               {"error_state", true},
               {"message", "jam"},
               {"lanes", json::array({"lane1"})}}},
             {"AFC_lane lane1", {{"map", json::array({"T0", "T2"})}}}});
    REQUIRE(r.has_value());
    CHECK(r->current_state == "Loading");
    CHECK(r->error_state);
    CHECK(r->message == "jam");
    CHECK(r->lane_maps == std::vector<std::string>{"T0,T2"});
}

TEST_CASE("Only a Creator 5 that can take a tool map at print start is sent one",
          "[toolchanger][zmod][print_start_params][2033]") {
    PrinterDiscovery reads_tools = zmod_c5_discovery();
    reads_tools.set_server_takes_print_start_tools(true);
    REQUIRE_FALSE(reads_tools.has_zmod_afc());
    PrinterDiscovery afclite_reads_tools = zmod_c5_afclite_discovery();
    afclite_reads_tools.set_server_takes_print_start_tools(true);
    REQUIRE(helix::print_start::takes_tool_slots(afclite_reads_tools));
    PrinterDiscovery klipper;
    klipper.parse_objects(
        json::array({"toolchanger", "tool T0", "tool T1", "extruder", "extruder1"}));

    struct Row {
        const char* name;
        PrinterDiscovery hw;
        bool native; // else the job file is rewritten
        const char* tools;
    };
    const Row rows[] = {
        {"built-in AFC", zmod_c5_builtin_afc_discovery(), true, "2,,1"},
        {"reads tools, AFC off", reads_tools, true, "2,,1"},
        {"older Z-Mod", zmod_c5_discovery(), false, ""},
        {"older, afclite", zmod_c5_afclite_discovery(), false, ""},
        {"afclite, reads tools", afclite_reads_tools, false, ""},
        {"klipper-toolchanger", klipper, false, ""},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ToolChangerHelper tc(4);
        tc.set_discovery(row.hw);
        const auto params = tc.print_start_params({{0, 1}, {2, 0}});
        if (row.native) {
            // Each head as its 1-based slot, and a pick is stored for Print to carry.
            CHECK(params == helix::PrintStartParams{{"tools", row.tools}});
            CHECK(tc.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
            CHECK(helix::printer::can_write_mapping_table(tc));
            REQUIRE(tc.set_tool_mapping(0, 1).success());
            CHECK(tc.get_tool_mapping().at(0) == 1);
            CHECK(tc.sent().empty()); // Z-Mod has no ASSIGN_TOOL
        } else {
            CHECK(params.empty());
            if (std::string(row.name) != "klipper-toolchanger") {
                CHECK(tc.get_remap_strategy() == AmsBackend::RemapStrategy::GcodeRewrite);
                CHECK(tc.set_tool_mapping(0, 1).result == AmsResult::NOT_SUPPORTED);
            }
        }
    }

    ToolChangerHelper tc(4);
    tc.set_discovery(zmod_c5_builtin_afc_discovery());
    // T4 does not exist on four heads, and slot 4 is no head: both left empty.
    CHECK(tc.print_start_params({{0, 0}, {1, 4}, {4, 1}}) ==
          helix::PrintStartParams{{"tools", "1"}});
    // Nothing was stored, so the print start must not count it or arm a restore.
    CHECK_FALSE(tc.set_tool_mapping(0, 4).success());
    CHECK(tc.get_tool_mapping().at(0) == 0);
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

TEST_CASE("Z-Mod's stored summary counts once, right after a completed run",
          "[toolchanger][zmod][calibration]") {
    namespace cal = helix::tool_offset_calibration;
    using Clock = std::chrono::steady_clock;
    ResultsCapture capture;
    const Clock::time_point start{};
    const auto line = [](const std::string& text, Clock::time_point at) {
        return cal::report_progress_line(text, at);
    };
    const auto head = [](int t) {
        return "// T" + std::to_string(t) + ": X=1.000000 Y=2.000000 Z=3.000000";
    };
    const auto summary = [&](Clock::time_point at) {
        bool all = true;
        for (int t = 0; t < 4; ++t) {
            all = line(head(t), at) && all;
        }
        return all;
    };
    const auto completed_run = [&]() {
        cal::end_progress_run();
        line("// [CALIB] T0: ...", start);
        REQUIRE(line("// Calibration complete.", start));
    };

    // No run: the lines are someone else's.
    CHECK(cal::is_progress_line(head(0)));
    CHECK_FALSE(summary(start));

    completed_run(); // long after the completion sentence
    CHECK_FALSE(summary(start + std::chrono::minutes(1)));
    completed_run(); // ended before the summary arrived
    cal::end_progress_run();
    CHECK_FALSE(summary(start));

    // Nothing is shown from a partial table: a garbled line (and a later
    // look-alike), a summary out of order, or one cut into by another line.
    const std::string nan_t2 = "// T2: X=nan Y=2.000000 Z=3.000000";
    const std::string nan_t3 = "// T3: X=nan Y=2.000000 Z=3.000000";
    const std::vector<std::vector<std::string>> broken = {
        {head(0), head(1), nan_t2, head(3)},
        {head(0), head(1), head(2), nan_t3, head(3)},
        {head(0), head(2), head(1), head(3)},
        {head(0), head(1), "// _T_IN T=1", head(2), head(3)},
    };
    for (size_t i = 0; i < broken.size(); ++i) {
        CAPTURE(i);
        completed_run();
        for (const std::string& text : broken[i]) {
            line(text, start);
        }
        CHECK(capture.results.empty());
    }

    completed_run();
    CHECK(summary(start + std::chrono::seconds(1)));
    CHECK(capture.results.size() == 1);
    CHECK_FALSE(summary(start + std::chrono::seconds(2)));
    CHECK(capture.results.size() == 1);
}

TEST_CASE("A Z-Mod run marks only the heads it said it skipped",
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
    REQUIRE(capture.results[0].offsets.size() == 4);
    for (size_t i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(capture.results[0].offsets[i].skipped == (i == 2));
    }

    // A skipped T0 is still the reference.
    cal::end_progress_run();
    capture.results.clear();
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
