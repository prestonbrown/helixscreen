// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Every backend states its tool map twice and the two must be inverses:
// SlotInfo::mapped_tool (the AMS panel's lane badge) and tool_to_slot_map (the lane the
// filament panel's Load/Unload/Purge buttons act on).

#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/qidi_box_test_access.h"
#include "ams_backend_ace.h"
#if HELIX_HAS_IFS
#include "ams_backend_ad5x_ifs.h"
#endif
#include "ams_backend_cfs.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_backend_toolchanger.h"
#include "ams_remap.h"
#include "ams_types.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_op_slot_resolver.h"
#include "test_helpers/backend_harness.h"
#include "toolchanger_addon.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using helix::printer::AmsBackendCfs;
using helix::ui::resolve_op_button_slot;

namespace {

// Slot -> tool as the AMS panel reads it, by global index.
int mapped_tool_of(const helix::AmsSystemInfo& info, int global_index) {
    const auto* slot = info.get_slot_global(global_index);
    return slot ? slot->mapped_tool : -99; // -99: slot absent, distinct from "unmapped"
}

// Tool -> slot as resolve_op_button_slot reads it.
int slot_of_tool(const helix::AmsSystemInfo& info, int tool) {
    if (tool < 0 || tool >= static_cast<int>(info.tool_to_slot_map.size())) {
        return -99; // no entry at all — the shape that caused the bug
    }
    return info.tool_to_slot_map[static_cast<size_t>(tool)];
}

/// Assert the two directions are inverses of each other across the whole system.
void require_symmetric(const helix::AmsSystemInfo& info) {
    for (int i = 0; i < info.total_slots; ++i) {
        int tool = mapped_tool_of(info, i);
        if (tool >= 0) {
            INFO("slot " << i << " claims T" << tool);
            CHECK(slot_of_tool(info, tool) == i);
        }
    }
    for (int t = 0; t < static_cast<int>(info.tool_to_slot_map.size()); ++t) {
        int slot = info.tool_to_slot_map[static_cast<size_t>(t)];
        if (slot >= 0) {
            INFO("T" << t << " resolves to slot " << slot);
            CHECK(mapped_tool_of(info, slot) == t);
        }
    }
}

// CFS

/// Minimal single-unit stock box payload with a caller-supplied `map`.
///
/// Occupancy fields are held constant (all four bays present) so the mapping is
/// the only thing under test; see make_single_unit_box in test_ams_backend_cfs.cpp
/// for the vender/remain_len presence rules being satisfied here.
json cfs_box_with_map(const json& map_obj) {
    json box = json::parse(R"({
        "state": "connect",
        "filament": 0,
        "auto_refill": 1,
        "enable": 1,
        "filament_useup": 0,
        "T1": {
            "state": "connect",
            "filament": "None",
            "temperature": "27",
            "dry_and_humidity": "48",
            "version": "1.1.3",
            "sn": "SERIAL",
            "material_type": ["101001", "101001", "101001", "101001"],
            "color_value": ["0FF0000", "000FF00", "00000FF", "0FFFFFF"],
            "change_color_num": ["-1", "-1", "-1", "-1"],
            "vender": ["unknown", "unknown", "unknown", "unknown"],
            "remain_len": ["52", "52", "52", "52"]
        }
    })");
    if (!map_obj.is_null()) {
        box["map"] = map_obj;
    }
    return box;
}

/// Drives the real CFS backend's protected status handler and captures gcode.
/// The name must not collide with test_ams_backend_cfs.cpp's helpers (ODR).
class CfsToolMapProbe : public AmsBackendCfs {
  public:
    CfsToolMapProbe() : AmsBackendCfs(nullptr, nullptr) {}
    ~CfsToolMapProbe() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed_box(const json& box) {
        handle_status_update(json{{"method", "notify_status_update"},
                                  {"params", json::array({json{{"box", box}}, 0})}});
    }

    helix::AmsError execute_gcode(const std::string& gcode) override {
        captured.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()> on_complete) override {
        captured.push_back(gcode);
        if (on_complete) {
            on_complete();
        }
        return helix::AmsErrorHelper::success();
    }

    std::vector<std::string> captured;
};

// ToolChanger

/// Drives the real toolchanger backend's protected status handler.
class ToolChangerMapProbe : public helix::AmsBackendToolChanger {
  public:
    explicit ToolChangerMapProbe(int tool_count) : helix::AmsBackendToolChanger(nullptr, nullptr) {
        std::vector<std::string> names;
        names.reserve(static_cast<size_t>(tool_count));
        for (int i = 0; i < tool_count; ++i) {
            names.push_back("T" + std::to_string(i));
        }
        set_discovered_tools(std::move(names));
        // check_preconditions() refuses everything while the backend is stopped.
        running_ = true;
    }
    ~ToolChangerMapProbe() override {
        // change_tool()'s dispatch is resolved by a gcode ack that never comes
        // here; draining keeps scripts/check_update_queue_leaks.py quiet.
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const json& status) {
        handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }

    // client_ is null, so ensure_homed_then() routes straight to execute_gcode();
    // both overloads are captured because dispatch paths use the 2-arg form.
    helix::AmsError execute_gcode(const std::string& gcode) override {
        captured.push_back(gcode);
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()> on_complete) override {
        captured.push_back(gcode);
        if (on_complete) {
            on_complete();
        }
        return helix::AmsErrorHelper::success();
    }
    // A dispatch that unwinds on a rejection sends through this form.
    helix::AmsError execute_gcode(const std::string& gcode,
                                  helix::SharedCallback<void()> on_complete,
                                  helix::SharedCallback<void(const MoonrakerError&)> /*on_error*/,
                                  bool /*silent*/) override {
        return execute_gcode(gcode, std::move(on_complete));
    }

    std::vector<std::string> captured;
};

} // namespace

// CFS — box.map is the one source; mapped_tool is derived from it

TEST_CASE("CFS box.map publishes the same mapping in both directions", "[ams][cfs][tool_map]") {
    const json identity{{"T1A", "T1A"}, {"T1B", "T1B"}, {"T1C", "T1C"}, {"T1D", "T1D"}};
    const json remap{{"T1A", "T1C"}};
    // Community Kalico box.py: a `slots` array and no `map`.
    const json flat = json::parse(R"({
        "fluidd_widget_version": 3,
        "loaded_slot": 1,
        "slots": [
            {"index": 0, "present": true, "loaded": false, "material": "PLA", "color": "#FF0000"},
            {"index": 1, "present": true, "loaded": true,  "material": "PETG", "color": "#00FF00"},
            {"index": 2, "present": true, "loaded": false, "material": "ABS", "color": "#0000FF"},
            {"index": 3, "present": false, "loaded": false, "material": "", "color": ""}
        ]
    })");
    auto seated = [&](const char* bay) {
        json box = cfs_box_with_map(remap);
        box["T1"]["filament"] = bay;
        return box;
    };
    struct Row {
        const char* name;
        json box;
        std::vector<int> slot_of; // tool -> slot
        std::optional<int> current_slot;
        std::optional<int> current_tool;
    };
    const Row rows[] = {
        {"identity map", cfs_box_with_map(identity), {0, 1, 2, 3}, {}, {}},
        {"no map key", cfs_box_with_map(json(nullptr)), {0, 1, 2, 3}, {}, {}},
        // Lane 2 is spoken for, so T2 does not get it back by identity fallback.
        {"T0 remapped to lane 2", cfs_box_with_map(remap), {2, 1, -1, 3}, {}, {}},
        {"swap", cfs_box_with_map(json{{"T1A", "T1C"}, {"T1C", "T1A"}}), {2, 1, 0, 3}, {}, {}},
        {"seated lane is remapped", seated("C"), {2, 1, -1, 3}, 2, 0},
        // No tool routes through lane 0. A seated lane publishes its own index, never -1:
        // ToolState would clamp -1 to T0 and the color swatch would hide.
        {"seated lane no tool maps to", seated("A"), {2, 1, -1, 3}, 0, 0},
        {"flat schema", flat, {0, 1, 2, 3}, {}, {}},
    };

    for (const Row& row : rows) {
        INFO(row.name);
        auto info = AmsBackendCfs::parse_box_status(row.box);
        REQUIRE(info.total_slots == 4);
        REQUIRE(info.tool_to_slot_map.size() == 4);
        for (int t = 0; t < 4; ++t) {
            INFO("T" << t);
            CHECK(slot_of_tool(info, t) == row.slot_of[static_cast<size_t>(t)]);
            if (row.slot_of[static_cast<size_t>(t)] >= 0) {
                CHECK(resolve_op_button_slot(info, t, 4) == row.slot_of[static_cast<size_t>(t)]);
            }
        }
        require_symmetric(info);
        if (row.current_slot) {
            CHECK(info.current_slot == *row.current_slot);
            CHECK(info.current_tool == *row.current_tool);
        }
    }
}

TEST_CASE("CFS set_tool_mapping moves both directions until firmware says otherwise",
          "[ams][cfs][tool_map]") {
    // BOX_MODIFY_TN is fire-and-forget, and K1 firmware never confirms it, so the
    // optimistic write is what the UI reads until a box frame replaces it.
    const json identity{{"T1A", "T1A"}, {"T1B", "T1B"}, {"T1C", "T1C"}, {"T1D", "T1D"}};
    CfsToolMapProbe backend;
    backend.feed_box(cfs_box_with_map(identity));
    REQUIRE(backend.set_tool_mapping(/*tool_number=*/0, /*slot_index=*/2).success());

    auto info = backend.get_system_info();
    CHECK(slot_of_tool(info, 0) == 2);
    CHECK(mapped_tool_of(info, 2) == 0);
    CHECK(mapped_tool_of(info, 0) == -1);
    CHECK(slot_of_tool(info, 2) == -1);
    CHECK(resolve_op_button_slot(info, /*selected_tool=*/0, /*tool_count=*/4) == 2);
    require_symmetric(info);
    CHECK(backend.get_tool_mapping() == info.tool_to_slot_map);
    REQUIRE_FALSE(backend.captured.empty());
    CHECK(backend.captured.back() == "BOX_MODIFY_TN T1A=T1C");

    backend.feed_box(cfs_box_with_map(identity));
    info = backend.get_system_info();
    CHECK(info.tool_to_slot_map == std::vector<int>{0, 1, 2, 3});
    require_symmetric(info);
}

// ToolChanger — ASSIGN_TOOL remap, and tool number != slot index

TEST_CASE("ToolChanger remap: both directions, mounting by slot, and reset",
          "[ams][toolchanger][tool_map]") {
    ToolChangerMapProbe backend(4);
    backend.feed(json{{"toolchanger", {{"status", "ready"}, {"tool_number", -1}}}});
    REQUIRE(backend.set_tool_mapping(/*tool_number=*/0, /*slot_index=*/2).success());

    auto info = backend.get_system_info();
    CHECK(slot_of_tool(info, 0) == 2);
    CHECK(mapped_tool_of(info, 2) == 0);
    // Lane 0's tool takes the number lane 2's tool gave up.
    CHECK(mapped_tool_of(info, 0) == 2);
    CHECK(slot_of_tool(info, 2) == 0);
    CHECK(resolve_op_button_slot(info, /*selected_tool=*/0, /*tool_count=*/4) == 2);
    require_symmetric(info);
    // One script: T0 parks on the spare 1000 while T2 takes 0, then takes 2.
    CHECK(backend.captured == std::vector<std::string>{"ASSIGN_TOOL TOOL=\"tool T0\" N=1000\n"
                                                       "ASSIGN_TOOL TOOL=\"tool T2\" N=0\n"
                                                       "ASSIGN_TOOL TOOL=\"tool T0\" N=2"});

    // A tap on lane 2 mounts lane 2's toolhead, bypassing the remap.
    backend.captured.clear();
    REQUIRE(backend.change_tool(2).success());
    REQUIRE_FALSE(backend.captured.empty());
    CHECK(backend.captured.back() == "SELECT_TOOL TOOL=\"tool T2\"");

    // toolchanger.tool_number is the assigned number, not the slot index.
    backend.feed(json{{"toolchanger", {{"status", "ready"}, {"tool_number", 0}}}});
    info = backend.get_system_info();
    CHECK(info.current_tool == 0);
    CHECK(info.current_slot == 2);
    CHECK(backend.get_current_slot() == 2);
    REQUIRE(info.get_slot_global(2) != nullptr);
    CHECK(info.get_slot_global(2)->status == helix::SlotStatus::LOADED);
    REQUIRE(info.get_slot_global(0) != nullptr);
    CHECK(info.get_slot_global(0)->status == helix::SlotStatus::AVAILABLE);
    CHECK(backend.can_unload_from_toolhead(2));
    CHECK_FALSE(backend.can_unload_from_toolhead(0));

    REQUIRE(backend.reset_tool_mappings().success());
    info = backend.get_system_info();
    CHECK(info.tool_to_slot_map == std::vector<int>{0, 1, 2, 3});
    require_symmetric(info);
}

TEST_CASE("ToolChanger apply_user_edit remaps, and a default mapped_tool leaves the map",
          "[ams][toolchanger][tool_map][slot-edit-remap]") {
    ToolChangerMapProbe backend(4);
    helix::SlotInfo edit = backend.get_slot_info(1);
    edit.mapped_tool = 3;
    REQUIRE(helix::test::apply_edit(backend, 1, edit).success());

    auto info = backend.get_system_info();
    CHECK(mapped_tool_of(info, 1) == 3);
    CHECK(slot_of_tool(info, 3) == 1);
    CHECK(mapped_tool_of(info, 3) == 1);
    CHECK(slot_of_tool(info, 1) == 3);
    require_symmetric(info);
    CHECK(backend.captured == std::vector<std::string>{"ASSIGN_TOOL TOOL=\"tool T3\" N=1000\n"
                                                       "ASSIGN_TOOL TOOL=\"tool T1\" N=3\n"
                                                       "ASSIGN_TOOL TOOL=\"tool T3\" N=1"});

    // A Spoolman sync builds a default SlotInfo (mapped_tool -1).
    backend.captured.clear();
    helix::SlotInfo synced;
    synced.material = "PLA";
    REQUIRE(helix::test::apply_edit(backend, 1, synced).success());
    for (const auto& g : backend.captured) {
        CHECK(g.rfind("ASSIGN_TOOL ", 0) != 0);
    }
    CHECK(backend.get_slot_info(1).mapped_tool == 3);
}

TEST_CASE("ToolChanger without klipper-toolchanger has no remap route",
          "[ams][toolchanger][tool_map][medusahc]") {
    // Klipper only logs an unknown ASSIGN_TOOL, so sending it would read as a
    // successful remap and the print would run on the firmware's mapping.
    ToolChangerMapProbe backend(6);
    helix::toolchanger_addon::ToolCommands own_commands;
    own_commands.present = true;
    own_commands.provider_name = "MedusaHC";
    own_commands.select_prefix = "T";
    backend.set_tool_commands(own_commands);

    // Rewriting the job is the only route: it remaps, but writes no table.
    CHECK(backend.get_remap_strategy() == helix::AmsBackend::RemapStrategy::GcodeRewrite);
    CHECK(helix::printer::can_remap(backend));
    CHECK_FALSE(helix::printer::can_write_mapping_table(backend));

    backend.captured.clear();
    CHECK_FALSE(backend.set_tool_mapping(/*tool_number=*/2, /*slot_index=*/4).success());
    backend.reset_tool_mappings();
    CHECK(backend.captured.empty());
}

#if HELIX_HAS_IFS
// AD5X IFS — the standalone module's own macros map T0..T3 to its four ports

TEST_CASE("AD5X IFS module identity map publishes both directions", "[ams][ad5x_ifs][tool_map]") {
    helix::test::StartedBackend<helix::AmsBackendAd5xIfs> backend;
    backend.fire_status(json{{"ifs",
                              {{"connected", true},
                               {"error", nullptr},
                               {"channel_count", 4},
                               {"state", 5},
                               {"activity", "ready"},
                               {"activity_channel", 0},
                               {"active_channel", 0},
                               {"loaded_channels", json::array()},
                               {"moving_channels", json::array()},
                               {"pending_insert_channels", json::array()},
                               {"params", json::object()}}}});

    auto info = backend.get_system_info();
    REQUIRE(info.total_slots == 4);
    // Tool-indexed and 16 wide, -1 past the four ports.
    REQUIRE(info.tool_to_slot_map.size() == 16);
    for (int i = 0; i < 4; ++i) {
        CHECK(mapped_tool_of(info, i) == i);
        CHECK(slot_of_tool(info, i) == i);
    }
    for (int t = 4; t < 16; ++t) {
        CHECK(slot_of_tool(info, t) == -1);
    }
    require_symmetric(info);
    // The module's identity is no table the user owns: nothing to edit or publish.
    CHECK(backend.get_tool_mapping().empty());
    CHECK_FALSE(backend.owns_tool_mapping_table());
}
#endif // HELIX_HAS_IFS

// QIDI Box — value_t<N> remap must publish both directions

TEST_CASE("QIDI Box save_variables publish the same mapping in both directions",
          "[ams][qidi][qidi_box][tool_map]") {
    struct Row {
        const char* name;
        std::vector<json> frames;
        std::vector<int> slot_of; // tool -> slot
    };
    const Row rows[] = {
        {"no frames", {}, {0, 1, 2, 3}},
        {"one remap", {json{{"value_t0", "slot2"}}}, {2, 1, -1, 3}},
        {"swap", {json{{"value_t0", "slot2"}, {"value_t2", "slot0"}}}, {2, 1, 0, 3}},
        {"two boxes", {json{{"box_count", 2}}}, {0, 1, 2, 3, 4, 5, 6, 7}},
        {"remap into the second box",
         {json{{"box_count", 2}}, json{{"value_t0", "slot5"}}},
         {5, 1, 2, 3, 4, -1, 6, 7}},
        // Moonraker pushes deltas: slot state without value_t<N> keeps the mapping.
        {"slot-only delta",
         {json{{"value_t0", "slot2"}}, json{{"slot2", 2}, {"last_load_slot", "slot2"}}},
         {2, 1, -1, 3}},
    };

    for (const Row& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<helix::AmsBackendQidi> backend;
        for (const json& vars : row.frames) {
            fire_vars(backend, vars);
        }
        const auto info = backend.get_system_info();
        const int count = static_cast<int>(row.slot_of.size());
        REQUIRE(info.total_slots == count);
        CHECK(info.tool_to_slot_map == row.slot_of);
        require_symmetric(info);
        CHECK(resolve_op_button_slot(info, /*selected_tool=*/0, count) == row.slot_of[0]);
        // The print-start remap snapshot and the AMS context menu read this one.
        CHECK(backend.owns_tool_mapping_table());
        CHECK(backend.get_tool_mapping() == row.slot_of);
        if (std::string(row.name) == "slot-only delta") {
            CHECK(info.current_slot == 2);
            CHECK(info.current_tool == 0);
        }
    }
}

// ACE — no per-slot tool mapping exists, and that is the correct answer

namespace {

class AceToolMapProbe : public helix::AmsBackendAce {
  public:
    AceToolMapProbe() : helix::AmsBackendAce(nullptr, nullptr) {}
    void feed_info(const json& data) {
        parse_info_response(data);
    }
    void feed_slots(const json& data) {
        parse_slots_response(data);
    }
};

} // namespace

TEST_CASE("ACE publishes no tool mapping in either direction", "[ams][ace][tool_map]") {
    // ACE Pro is a hub with no tool number per lane: an invented map would be
    // worse than none.
    AceToolMapProbe ace;
    ace.feed_info(json{{"slot_count", 4}});
    ace.feed_slots(json{{"slots",
                         {{{"index", 0}, {"color", "#FF0000"}, {"material", "PLA"}},
                          {{"index", 1}, {"color", "#00FF00"}, {"material", "PETG"}},
                          {{"index", 2}, {"color", "#0000FF"}, {"material", "ABS"}},
                          {{"index", 3}, {"color", "#FFFFFF"}, {"material", ""}}}}});

    CHECK_FALSE(ace.owns_tool_mapping_table());
    CHECK_FALSE(helix::printer::can_remap(ace));
    CHECK(ace.get_tool_mapping().empty());
    CHECK(ace.set_tool_mapping(0, 2).result == helix::AmsResult::NOT_SUPPORTED);

    auto info = ace.get_system_info();
    REQUIRE(info.total_slots == 4);
    CHECK(info.tool_to_slot_map.empty());
    for (int i = 0; i < 4; ++i) {
        CHECK(mapped_tool_of(info, i) == -1);
    }
}
