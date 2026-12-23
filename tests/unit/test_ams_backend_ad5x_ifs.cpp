// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/ad5x_ifs_test_fixtures.h"
#include "../test_helpers/unique_temp_dir.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_error.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/http_executor.h"
#include "filament_database.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "lane_source_store.h"
#include "moonraker_api_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/ad5x_ifs_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Ad5xIfsTestAccess;
using helix::AmsAction;
using helix::AmsBackendAd5xIfs;
using helix::PathSegment;
using helix::SlotStatus;

using helix::test::FrameRig;
using helix::test::GcodeCapturingBackend;
using helix::test::identity_tool_map;
using helix::test::json;
using helix::test::make_extruder;
using helix::test::make_head_sensor;
using helix::test::make_ifs_frame;
using helix::test::make_motion_sensor;
using helix::test::make_port_sensor;
using helix::test::make_save_variables;
using helix::test::plugin_rig_frame;
using helix::test::RegisteredAd5xIfs;
using helix::test::seed_standard_colors;
using helix::test::standard_variables;
using helix::test::WiredAd5xIfs;
using helix::test::wrap_notification;
using json = nlohmann::json;

TEST_CASE_METHOD(RegisteredAd5xIfs,
                 "AD5X IFS: manages_active_spool() is true so the UI never auto-writes Spoolman",
                 "[ams][ad5x][ifs][spoolman][1071]") {
    CHECK(backend.manages_active_spool() == true);
}

TEST_CASE("AD5X IFS applies one frame's objects together", "[ams][ad5x_ifs]") {
    FrameRig rig;
    json frame = plugin_rig_frame();

    SECTION("a plugin rig's whole frame") {
        rig.deliver(frame);
        const auto sys = rig.backend.get_system_info();
        CHECK(sys.current_tool == 1);
        CHECK(sys.current_slot == 0); // less_waste_tools routes T1 to port 1
        CHECK(sys.filament_loaded);   // the switch reads after the motion sensor
        CHECK(sys.endless_spool_enabled);
        CHECK(sys.units[0].slots[0].mapped_tool == 1);
        CHECK(sys.units[0].slots[1].mapped_tool == 0);
        CHECK(Ad5xIfsTestAccess::port_presence(rig.backend, 0));
        CHECK_FALSE(Ad5xIfsTestAccess::port_presence(rig.backend, 1));
        const auto materials = rig.backend.get_supported_materials();
        REQUIRE(materials);
        CHECK(std::find(materials->begin(), materials->end(), "PLA+") != materials->end());
        CHECK(rig.events == 1);
    }

    SECTION("the wire tool_map outranks the plugin's table in the same frame") {
        frame["ifs"] = json{{"tool_map", identity_tool_map()}};
        rig.deliver(frame);
        CHECK(Ad5xIfsTestAccess::tool_map(rig.backend)[1] == 2);
        CHECK(rig.backend.get_system_info().current_slot == 1);
        CHECK(rig.backend.remap_ready());
    }

    SECTION("the motion sensor alone speaks for the head") {
        frame.erase("zmod_ifs_switch_sensor head_switch_sensor");
        rig.deliver(frame);
        CHECK_FALSE(rig.backend.get_system_info().filament_loaded);
    }

    SECTION("conflicting plugin tables drop the rows and leave the sensors") {
        frame["save_variables"]["variables"]["bambufy_tools"] = json::array({4, 2, 4, 3});
        rig.deliver(frame);
        const auto sys = rig.backend.get_system_info();
        CHECK(sys.current_tool == -1);
        CHECK(Ad5xIfsTestAccess::tool_map(rig.backend)[0] == 1);
        CHECK(sys.filament_loaded);
        CHECK(sys.endless_spool_enabled);
    }
}

TEST_CASE("AD5X IFS tool_map frames publish only a changed table", "[ams][ad5x_ifs]") {
    FrameRig rig;
    const json table = {{"0", 2}, {"1", "3"}, {"2", 9}, {"3", 4}, {"99", 1}, {"x", 1}};
    rig.deliver(json{{"ifs", {{"tool_map", table}}}});
    const auto map = Ad5xIfsTestAccess::tool_map(rig.backend);
    CHECK(map[0] == 2);
    CHECK(map[1] == AmsBackendAd5xIfs::kUnmappedPort);
    CHECK(map[2] == AmsBackendAd5xIfs::kUnmappedPort);
    CHECK(map[3] == 4);
    CHECK(rig.events == 1);

    rig.deliver(json{{"ifs", {{"tool_map", table}}}});
    CHECK(rig.events == 1);
    CHECK(rig.backend.remap_ready());
}

TEST_CASE("AD5X IFS frames that state nothing publish nothing", "[ams][ad5x_ifs]") {
    FrameRig rig;
    const auto map_before = Ad5xIfsTestAccess::tool_map(rig.backend);
    rig.deliver(GENERATE(
        json{{"save_variables", json::object()}}, json{{"save_variables", {{"variables", 3}}}},
        json{{"save_variables", 7}}, json{{"gcode_macro _ifs_vars", json::object()}},
        json{{"gcode_macro _ifs_vars", {{"variable_backup", "on"}}}}, json{{"ifs", json::object()}},
        json{{"ifs", 3}}, json{{"ifs", {{"tool_map", 1}}}},
        json{{"filament_switch_sensor head_switch_sensor", json::object()}},
        json{{"extruder", {{"temperature", 20.0}}}}));
    CHECK(rig.events == 0);
    CHECK(Ad5xIfsTestAccess::tool_map(rig.backend) == map_before);
    CHECK_FALSE(rig.backend.remap_ready());
}

TEST_CASE("AD5X IFS set_tool_mapping emits IFS_MAP_TOOL", "[ams][ad5x_ifs]") {
    helix::test::StartedBackend<GcodeCapturingBackend> backend;
    backend.fire_status(make_ifs_frame(identity_tool_map()));

    // slot_index is 0-based (AmsBackend contract); the verb's SLOT= is the
    // 1-based lane. T2 -> lane 4.
    REQUIRE(backend.set_tool_mapping(2, 3).success());
    REQUIRE(backend.captured_gcodes.size() == 1);
    REQUIRE(backend.captured_gcodes[0] == "IFS_MAP_TOOL TOOL=2 SLOT=4");

    // The wire owns the table: no optimistic local write, so a firmware
    // refusal (a lane with no filament) leaves get_tool_mapping() reporting
    // what the printer actually has until an echo frame lands.
    REQUIRE(backend.get_tool_mapping()[2] == 2);

    // The echo frame is what promotes the new mapping.
    backend.fire_status(make_ifs_frame(json{{"0", 1}, {"1", 2}, {"2", 4}, {"3", 4}}));
    REQUIRE(backend.get_tool_mapping() == std::vector<int>{0, 1, 3, 3});
}

TEST_CASE("AD5X IFS set_tool_mapping rejects a slot the wire cannot address", "[ams][ad5x_ifs]") {
    helix::test::StartedBackend<GcodeCapturingBackend> backend;
    backend.fire_status(make_ifs_frame(identity_tool_map()));

    // The wire has no "unmapped" state — every tool always aims at a lane —
    // so an out-of-range slot is a structural error, not a verb to send.
    REQUIRE_FALSE(backend.set_tool_mapping(0, 4).success());
    REQUIRE_FALSE(backend.set_tool_mapping(0, -1).success());
    REQUIRE(backend.captured_gcodes.empty());

    // The tool bound is the backend's addressable register. A tool beyond the
    // firmware's own lane count is the FIRMWARE's refusal to make (surfaced
    // by the gcode error path), so the verb goes out rather than being
    // pre-validated here.
    REQUIRE_FALSE(backend.set_tool_mapping(AmsBackendAd5xIfs::kToolMapSize, 0).success());
    REQUIRE(backend.captured_gcodes.empty());
    REQUIRE(backend.set_tool_mapping(15, 0).success());
    REQUIRE(backend.captured_gcodes.size() == 1);
    REQUIRE(backend.captured_gcodes[0] == "IFS_MAP_TOOL TOOL=15 SLOT=1");
}

TEST_CASE("AD5X IFS reset_tool_mappings emits the firmware reset verb", "[ams][ad5x_ifs]") {
    helix::test::StartedBackend<GcodeCapturingBackend> backend;
    backend.fire_status(make_ifs_frame(identity_tool_map()));

    REQUIRE(backend.reset_tool_mappings().success());
    REQUIRE(backend.captured_gcodes.size() == 1);
    REQUIRE(backend.captured_gcodes[0] == "IFS_MAP_TOOL RESET=1");

    // Without the wire table there is nothing to reset — not_supported, the
    // base contract's answer, stands.
    GcodeCapturingBackend ungated(nullptr, nullptr);
    REQUIRE_FALSE(ungated.reset_tool_mappings().success());
    REQUIRE(ungated.captured_gcodes.empty());
}

// lessWaste reads its color and type lists by TOOL, all 16 of them (#1247);
// bambufy reads 4 entries by port.
TEST_CASE("AD5X IFS builds each plugin's list payloads", "[ams][ad5x_ifs]") {
    struct Row {
        const char* name;
        const char* prefix;
        json tools; // null = nothing published, tool map all unmapped
        const char* colors;
        const char* types;
        const char* tool_value; // nullptr = not written
    };
    const Row rows[] = {
        {"lessWaste, unmapped table falls back to identity", "less_waste", nullptr,
         "\"['FF0000', '00FF00', '0000FF', 'FFFFFF', '', '', '', '', '', '', '', '', '', '', '', "
         "'']\"",
         "\"['PLA', 'PETG', 'ABS', 'TPU', '', '', '', '', '', '', '', '', '', '', '', '']\"",
         nullptr},
        {"lessWaste, identity", "less_waste",
         json::array({1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5}),
         "\"['FF0000', '00FF00', '0000FF', 'FFFFFF', '', '', '', '', '', '', '', '', '', '', '', "
         "'']\"",
         "\"['PLA', 'PETG', 'ABS', 'TPU', '', '', '', '', '', '', '', '', '', '', '', '']\"",
         "\"[1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5]\""},
        {"lessWaste, swapped with T15", "less_waste",
         json::array({2, 1, 4, 3, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 1}),
         "\"['00FF00', 'FF0000', 'FFFFFF', '0000FF', '', '', '', '', '', '', '', '', '', '', '', "
         "'FF0000']\"",
         "\"['PETG', 'PLA', 'TPU', 'ABS', '', '', '', '', '', '', '', '', '', '', '', 'PLA']\"",
         nullptr},
        {"bambufy", "bambufy", nullptr, "\"['FF0000', '00FF00', '0000FF', 'FFFFFF']\"",
         "\"['PLA', 'PETG', 'ABS', 'TPU']\"", nullptr},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
        auto& backend = *reg;
        seed_standard_colors(backend);
        Ad5xIfsTestAccess::set_var_prefix(backend, row.prefix);
        if (!row.tools.is_null()) {
            Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
            backend.fire_status(make_save_variables(json{{"less_waste_tools", row.tools}}));
        }
        CHECK(Ad5xIfsTestAccess::build_colors(backend) == row.colors);
        CHECK(Ad5xIfsTestAccess::build_types(backend) == row.types);
        if (row.tool_value) {
            CHECK(Ad5xIfsTestAccess::build_tools(backend) == row.tool_value);
        }
    }
}

TEST_CASE("AD5X IFS slot status and path segments follow the sensors", "[ams][ad5x_ifs]") {
    const json stock = make_save_variables(standard_variables()); // T0 on port 1
    const auto with = [](json frame, const std::vector<json>& sensors) {
        for (const auto& sensor : sensors) {
            frame.update(sensor);
        }
        return frame;
    };
    const json port1 = make_port_sensor(1, true);
    const json head = make_head_sensor(true);
    struct Row {
        const char* name;
        json frame;
        bool colors; // the four ports seeded as holding filament
        int slot;
        std::optional<SlotStatus> status;
        std::optional<PathSegment> slot_segment;
        PathSegment segment;
    };
    const Row rows[] = {
        {"nothing", json::object(), false, 0, std::nullopt, std::nullopt, PathSegment::NONE},
        {"head only", head, false, 0, std::nullopt, std::nullopt, PathSegment::NOZZLE},
        {"active port, head empty", with(stock, {port1}), false, 0, std::nullopt, std::nullopt,
         PathSegment::LANE},
        {"active port at the head", with(stock, {port1, head}), false, 0, SlotStatus::LOADED,
         PathSegment::NOZZLE, PathSegment::NOZZLE},
        {"idle port with filament", with(stock, {make_port_sensor(2, true)}), false, 1,
         SlotStatus::AVAILABLE, PathSegment::HUB, PathSegment::NONE},
        {"idle port known by its color", stock, true, 2, std::nullopt, PathSegment::HUB,
         PathSegment::LANE},
        {"empty port", with(stock, {make_port_sensor(3, false)}), false, 2, SlotStatus::EMPTY,
         PathSegment::NONE, PathSegment::NONE},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
        auto& backend = *reg;
        Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
        if (row.colors) {
            seed_standard_colors(backend);
        }
        backend.fire_status(row.frame);
        if (row.status) {
            CHECK(backend.get_slot_info(row.slot).status == *row.status);
        }
        if (row.slot_segment) {
            CHECK(backend.get_slot_filament_segment(row.slot) == *row.slot_segment);
        }
        CHECK(backend.get_filament_segment() == row.segment);
        CHECK(backend.get_slot_filament_segment(-1) == PathSegment::NONE);
        CHECK(backend.get_slot_filament_segment(4) == PathSegment::NONE);
    }
}

TEST_CASE("AD5X IFS a head or motion reading completes a load or unload", "[ams][ad5x_ifs]") {
    struct Row {
        const char* name;
        json reading;
        AmsAction action;
        AmsAction after;
    };
    const Row rows[] = {
        {"head made, loading", make_head_sensor(true), AmsAction::LOADING, AmsAction::IDLE},
        {"head clear, unloading", make_head_sensor(false), AmsAction::UNLOADING, AmsAction::IDLE},
        {"head clear, loading", make_head_sensor(false), AmsAction::LOADING, AmsAction::LOADING},
        {"motion seen, loading", make_motion_sensor(true), AmsAction::LOADING, AmsAction::IDLE},
        {"motion gone, unloading", make_motion_sensor(false), AmsAction::UNLOADING,
         AmsAction::IDLE},
        {"motion gone, loading", make_motion_sensor(false), AmsAction::LOADING, AmsAction::LOADING},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
        auto& backend = *reg;
        Ad5xIfsTestAccess::set_action(backend, row.action);
        backend.fire_status(row.reading);
        CHECK(backend.get_current_action() == row.after);
    }
}

TEST_CASE_METHOD(WiredAd5xIfs, "AD5X IFS handles wrapped notify_status_update", "[ams][ad5x_ifs]") {
    Ad5xIfsTestAccess::set_has_ifs_vars(backend, true);
    json status = make_save_variables(standard_variables());
    status.update(make_port_sensor(1, true));
    status.update(make_head_sensor(true));
    backend.fire_status(wrap_notification(status));

    CHECK(Ad5xIfsTestAccess::port_presence(backend, 0));
    CHECK(Ad5xIfsTestAccess::head_filament(backend));
    const auto sys = backend.get_system_info();
    CHECK(sys.current_tool == 0);
    CHECK(sys.current_slot == 0);
    CHECK(sys.filament_loaded);
    CHECK(backend.get_slot_info(0).status == SlotStatus::LOADED);
}

TEST_CASE("AD5X IFS clear_fault and reset each release the lock and send no stop",
          "[ams][ad5x_ifs][clear_fault]") {
    helix::test::StartedBackend<GcodeCapturingBackend> backend;
    Ad5xIfsTestAccess::set_action(backend, AmsAction::LOADING);
    Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(120));
    REQUIRE(backend.get_current_action() == AmsAction::ERROR);

    SECTION("clear_fault") {
        REQUIRE(backend.clear_fault(0).success());
    }
    SECTION("reset") {
        // The sidebar's Reset skips clear_fault() on this promise.
        REQUIRE(backend.reset_retires_fault());
        REQUIRE(backend.reset().success());
    }
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(backend.captured_gcodes == std::vector<std::string>{"IFS_UNLOCK"});
}

// A purge runs far longer than the other phases, so PURGING has its own budget,
// counted from the last motion the IFS sensor saw.
TEST_CASE("AD5X IFS action timeout follows the phase's budget", "[ams][ad5x_ifs]") {
    struct Row {
        const char* name;
        AmsAction action;
        int age;
        bool motion;
        AmsAction after;
    };
    const Row rows[] = {
        {"loading", AmsAction::LOADING, 120, false, AmsAction::ERROR},
        {"unloading", AmsAction::UNLOADING, 120, false, AmsAction::ERROR},
        {"loading in budget", AmsAction::LOADING, 30, false, AmsAction::LOADING},
        {"idle", AmsAction::IDLE, 120, false, AmsAction::IDLE},
        {"purging past the other budget", AmsAction::PURGING, 200, false, AmsAction::PURGING},
        {"purging stalled", AmsAction::PURGING, 241, false, AmsAction::ERROR},
        {"purging still moving", AmsAction::PURGING, 300, true, AmsAction::PURGING},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
        Ad5xIfsTestAccess::set_action(backend, row.action);
        Ad5xIfsTestAccess::set_action_age(backend, std::chrono::seconds(row.age));
        if (row.motion) {
            backend.fire_status(make_motion_sensor(true));
        }
        Ad5xIfsTestAccess::run_action_timeout(backend);
        CHECK(backend.get_system_info().action == row.after);
    }
}

// The sidebar's stall watchdog reaches the backend only through
// get_system_info(), so that call runs the detector itself: a starved status
// feed sends no frame that could (#1065).
TEST_CASE_METHOD(WiredAd5xIfs,
                 "AD5X IFS flags an operation indeterminate only while progress stalls",
                 "[ams][ad5x_ifs][1065]") {
    Ad5xIfsTestAccess::set_head_filament(backend, false);
    Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/false);
    const auto stalled = [this] { return backend.get_system_info().operation_indeterminate; };

    // Each new temperature restarts the clock, however far apart the frames are.
    for (double temp : {100.0, 130.0, 160.0, 190.0}) {
        Ad5xIfsTestAccess::set_progress_age(backend, std::chrono::seconds(7));
        CHECK_FALSE(stalled());
        backend.fire_status(make_extruder(temp, 230.0));
        CHECK_FALSE(stalled());
    }
    Ad5xIfsTestAccess::set_progress_age(backend, std::chrono::seconds(10));
    CHECK(stalled());
    backend.fire_status(make_extruder(190.0, 230.0)); // a repeated value is no progress
    CHECK(stalled());
    CHECK(backend.get_current_action() == AmsAction::HEATING);

    SECTION("a changed value clears it") {
        backend.fire_status(make_extruder(200.0, 230.0));
        CHECK_FALSE(stalled());
    }
    SECTION("completing the operation clears it") {
        Ad5xIfsTestAccess::finalize_op_after_macro(backend, /*is_unload=*/false);
        REQUIRE(backend.get_current_action() == AmsAction::IDLE);
        CHECK_FALSE(stalled());
        CHECK_FALSE(Ad5xIfsTestAccess::operation_indeterminate(backend));
    }
}

TEST_CASE("AD5X IFS walks a load and an unload through their phases",
          "[ams][ad5x_ifs][phase][1065]") {
    helix::test::RegisteredWired<AmsBackendAd5xIfs> reg;
    auto& backend = *reg;
    // Read through get_system_info(), which the step tracker is driven from.
    const auto at = [&backend](AmsAction action, int phase, const char* detail) {
        const auto info = backend.get_system_info();
        CHECK(info.action == action);
        CHECK(info.operation_phase == phase);
        CHECK(info.operation_detail == detail);
    };

    SECTION("unload") {
        Ad5xIfsTestAccess::set_head_filament(backend, true);
        Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/true);
        CHECK(Ad5xIfsTestAccess::phase_active(backend));
        at(AmsAction::HEATING, 0, "Heating nozzle"); // no temperature seen to name
        backend.fire_status(make_extruder(185.0, 230.0));
        at(AmsAction::HEATING, 0, "Heating nozzle to 230°C (185°C)");
        backend.fire_status(make_extruder(230.0, 230.0));
        at(AmsAction::CUTTING, 1, "Cutting filament");
        backend.fire_status(make_head_sensor(false));
        at(AmsAction::UNLOADING, 2, "Retracting filament from nozzle");
        Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(120));
    }
    SECTION("load") {
        Ad5xIfsTestAccess::set_head_filament(backend, false);
        Ad5xIfsTestAccess::begin_phase(backend, /*is_unload=*/false);
        backend.fire_status(make_extruder(190.0, 230.0));
        CHECK(backend.get_current_action() == AmsAction::HEATING);
        CHECK(backend.get_system_info().operation_phase == 0);
        backend.fire_status(make_extruder(230.0, 230.0));
        at(AmsAction::LOADING, 1, "Feeding filament to nozzle");
        backend.fire_status(make_head_sensor(true));
        at(AmsAction::PURGING, 2, "Purging old filament");
        Ad5xIfsTestAccess::check_action_timeout(backend, std::chrono::seconds(250));
    }
    // The timeout ends the walk: no active step, and the detail stays for the
    // error center.
    CHECK(backend.get_current_action() == AmsAction::ERROR);
    CHECK(backend.get_system_info().operation_phase == -1);
    CHECK_FALSE(Ad5xIfsTestAccess::operation_detail(backend).empty());
    CHECK_FALSE(Ad5xIfsTestAccess::phase_active(backend));
}

using json = nlohmann::json;

namespace {

json port_sensor(int port_1based) {
    return json{
        {std::string("filament_switch_sensor _ifs_port_sensor_") + std::to_string(port_1based),
         {{"filament_detected", true}}}};
}

/// Two labelled lanes of Adventurer5M.json, to follow a `"channel": N`.
constexpr const char* kTwoLanes =
    R"(,"ffmColor1":"#FF0000","ffmType1":"PLA","ffmColor2":"#00FF00","ffmType2":"PETG")";

} // namespace

TEST_CASE("The path shows no lane while the active tool's own lane holds no filament",
          "[ams][ad5x_ifs][path][2044]") {
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
    backend.fire_status(make_save_variables(
        json{{"less_waste_tools", json::array({1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5})},
             {"less_waste_current_tool", 0}}));
    REQUIRE(Ad5xIfsTestAccess::active_tool(backend) == 0);
    REQUIRE(backend.get_tool_mapping() == std::vector<int>{0, 1, 2, 3});

    // Another lane holds filament; the one T0 feeds does not.
    backend.fire_status(port_sensor(2));
    REQUIRE(Ad5xIfsTestAccess::port_presence(backend, 1));
    REQUIRE_FALSE(Ad5xIfsTestAccess::port_presence(backend, 0));
    CHECK(backend.get_filament_segment() == PathSegment::NONE);

    backend.fire_status(port_sensor(1));
    CHECK(backend.get_filament_segment() == PathSegment::LANE);
}

TEST_CASE_METHOD(LVGLTestFixture, "The loaded mark moves to the lane the file names as seated",
                 "[ams][ad5x_ifs][lane_truth][2044]") {
    helix::test::RegisteredBackend<AmsBackendAd5xIfs> backend_reg{nullptr, nullptr};
    auto& backend = *backend_reg;
    Ad5xIfsTestAccess::set_head_filament(backend, true);
    Ad5xIfsTestAccess::set_port_presence(backend, 0, true);
    Ad5xIfsTestAccess::set_port_presence(backend, 1, true);

    Ad5xIfsTestAccess::parse_adventurer_json(backend, std::string(R"({"FFMInfo":{"channel":1)") +
                                                          kTwoLanes + "}}");
    REQUIRE(backend.get_system_info().current_slot == 0);
    REQUIRE(backend.get_slot_info(0).status == SlotStatus::LOADED);

    // The printer seated lane 2 with no frame to say so; the file is how it tells.
    Ad5xIfsTestAccess::parse_adventurer_json(backend, std::string(R"({"FFMInfo":{"channel":2)") +
                                                          kTwoLanes + "}}");
    REQUIRE(backend.get_system_info().current_slot == 1);
    CHECK(backend.get_slot_info(1).status == SlotStatus::LOADED);
    CHECK(backend.get_slot_info(0).status == SlotStatus::AVAILABLE);
}

using json = nlohmann::json;

namespace {

/// The lessWaste rows of a rig whose table is the identity: T<n> feeds lane
/// n+1, and T0 is active.
json identity_plugin_rows() {
    return make_save_variables(
        json{{"less_waste_tools", json::array({1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5})},
             {"less_waste_current_tool", 0}});
}

} // namespace

TEST_CASE("A plugin-backed remap moves each lane's tool badge at once",
          "[ams][ad5x_ifs][tool_map][2044]") {
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    Ad5xIfsTestAccess::set_ifs_macro_confirmed_missing(backend, false);
    backend.fire_status(identity_plugin_rows());
    REQUIRE(Ad5xIfsTestAccess::has_ifs_vars(backend));
    REQUIRE(backend.get_tool_mapping() == std::vector<int>{0, 1, 2, 3});
    REQUIRE(backend.get_slot_info(0).mapped_tool == 0);
    REQUIRE(backend.get_slot_info(1).mapped_tool == 1);

    // T0 onto lane 2: lane 2 now carries T0, and lane 1 carries no tool.
    (void)backend.set_tool_mapping(0, 1);
    REQUIRE(backend.get_tool_mapping() == std::vector<int>{1, 1, 2, 3});
    CHECK(backend.get_slot_info(1).mapped_tool == 0);
    CHECK(backend.get_slot_info(0).mapped_tool == -1);
}

// AmsBackendAd5xIfs::enable_bypass() refuses while the head sensor its unload
// routing trusts holds filament, as every other bypass backend does.

using helix::AmsResult;
using json = nlohmann::json;

namespace {

json head_switch(bool detected) {
    return json{{"zmod_ifs_switch_sensor head_switch_sensor", {{"filament_detected", detected}}}};
}

bool sent_gcode(helix::test::WiredBackend<AmsBackendAd5xIfs>& backend) {
    const auto& calls = backend.wire().fake_client().rpc_calls;
    return std::any_of(calls.begin(), calls.end(),
                       [](const auto& c) { return c.method == "printer.gcode.script"; });
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "AD5X IFS refuses bypass while the head holds filament",
                 "[ams][ad5x_ifs][bypass][bypass_guard]") {
    helix::test::StartedBackend<AmsBackendAd5xIfs> backend;
    backend.wire().fake_client().rpc_calls.clear();

    SECTION("filament at the head switch") {
        backend.fire_status(head_switch(true));
        // The reading the bypass chain asks before it enables.
        REQUIRE(backend.load_unloads_toolhead_now());
        const auto err = backend.enable_bypass();
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.technical_msg == "Unload filament first");
        CHECK_FALSE(backend.is_bypass_active());
        CHECK_FALSE(sent_gcode(backend));
    }
    SECTION("an empty head still enables bypass") {
        backend.fire_status(head_switch(false));
        REQUIRE_FALSE(backend.load_unloads_toolhead_now());
        REQUIRE(backend.enable_bypass().success());
        CHECK(backend.is_bypass_active());
    }
}
