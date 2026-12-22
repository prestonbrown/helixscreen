// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/ams_backend_qidi_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/zero_lane_numbering.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_device_action_value.h"
#include "ams_error.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "notice.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/qidi_box_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsAction;
using helix::AmsBackendQidi;
using helix::AmsType;
using helix::DryerInfo;
using helix::kAmsDefaultSlotColor;
using helix::PathTopology;
using helix::QidiBoxTestAccess;
using helix::SlotInfo;
using helix::SlotStatus;
using json = nlohmann::json;

using helix::test::clear_as_the_menu_does;
using helix::test::kControllerGenericPla;
using helix::test::kStockFilasExcerpt;
using helix::test::make_controller_slot_notification;
using helix::test::offers_try_again;
using helix::test::PausedPrint;
using helix::test::QidiHomingGuardFixture;
using helix::test::QidiTmpCacheDir;
using helix::test::RecordingQidiBackend;
using helix::test::RecordingQidiWithApi;

TEST_CASE("QIDI Box default system_info shape", "[ams][qidi_box]") {
    AmsBackendQidi backend(nullptr, nullptr);
    auto info = backend.get_system_info();

    REQUIRE(info.type == AmsType::QIDI_BOX);
    REQUIRE(info.total_slots == 4);
    REQUIRE(info.units.size() == 1);
    REQUIRE(info.units[0].slot_count == 4);
    REQUIRE(info.units[0].topology == PathTopology::HUB);
    // Only an explicit enable_box=0 disconnects the unit; one that has not
    // reported yet reads connected, so the UI does not flash "Disconnected".
    REQUIRE(info.units[0].connected);

    // A box is an ordinal, not a lane position: zero-based lane numbers leave it alone.
    ScopedZeroLaneNumbering from_zero;
    CHECK(AmsBackendQidi(nullptr, nullptr).get_system_info().units[0].name == "QIDI Box 1");
}

// Each physical box is its own four-slot AmsUnit; box_count chains up to four.
TEST_CASE("QIDI Box save_variables set the units and whether they are connected",
          "[ams][qidi_box]") {
    struct Row {
        const char* name;
        int enable_box;
        int box_count; // -1 when the frame does not state it
        int units;
    };
    for (const Row& row :
         {Row{"disabled", 0, -1, 1}, Row{"one box", 1, -1, 1}, Row{"two boxes", 1, 2, 2},
          Row{"no box", 1, 0, 0}, Row{"four boxes", 1, 4, 4}}) {
        INFO(row.name);
        helix::test::StartedBackend<AmsBackendQidi> backend;
        json vars{{"enable_box", row.enable_box}};
        if (row.box_count >= 0) {
            vars["box_count"] = row.box_count;
        }
        backend.fire_status(helix::save_variables_frame(vars));

        const auto info = backend.get_system_info();
        REQUIRE(static_cast<int>(info.units.size()) == row.units);
        CHECK(info.total_slots == row.units * 4);
        for (int u = 0; u < row.units; ++u) {
            const auto& unit = info.units[static_cast<size_t>(u)];
            CHECK(unit.connected == (row.enable_box == 1));
            CHECK(unit.slot_count == 4);
            CHECK(unit.first_slot_global_index == u * 4);
            for (size_t i = 0; i < unit.slots.size(); ++i) {
                CHECK(unit.slots[i].slot_index == static_cast<int>(i));
                CHECK(unit.slots[i].global_index == u * 4 + static_cast<int>(i));
            }
        }
    }

    helix::test::StartedBackend<AmsBackendQidi> backend;
    fire_vars(backend, json{{"enable_box", 0}});
    fire_vars(backend, json{{"enable_box", 1}, {"box_count", 2}, {"slot5", 2}});
    backend.fire_status(json{{"toolhead", {{"position", json::array({0, 0, 0, 0})}}}});
    CHECK(backend.get_system_info().units[0].connected);
    CHECK(backend.get_system_info().total_slots == 8);
    // The box publishes no toolhead sensor.
    CHECK_FALSE(backend.get_system_info().units[0].has_toolhead_sensor);
    const auto slot = backend.get_slot_info(5);
    CHECK(slot.slot_index == 1);
    CHECK(slot.global_index == 5);
    CHECK(slot.status == SlotStatus::LOADED);
    CHECK(backend.get_slot_info(99).slot_index == -1);
}

// save_variables slot<N> is box_stepper.py's state cursor.
TEST_CASE("QIDI Box per-slot state words map to SlotStatus", "[ams][qidi_box]") {
    struct Row {
        const char* meaning;
        int state;
        SlotStatus status;
    };
    for (const Row& row : {
             Row{"empty", 0, SlotStatus::EMPTY},
             Row{"parked in the box", 1, SlotStatus::AVAILABLE},
             Row{"loaded to the extruder", 2, SlotStatus::LOADED},
             // The foreground action carries the transition, so no flicker.
             Row{"mid-transition", 3, SlotStatus::AVAILABLE},
             Row{"slot load failed", -1, SlotStatus::BLOCKED},
             Row{"extruder load failed", -2, SlotStatus::BLOCKED},
             Row{"runout during print", -3, SlotStatus::BLOCKED},
         }) {
        INFO(row.meaning);
        helix::test::StartedBackend<AmsBackendQidi> backend;
        fire_vars(backend, json{{"slot0", row.state}});
        CHECK(backend.get_system_info().units[0].slots[0].status == row.status);
    }
}

// value_t<N>="slot<M>" means tool N prints from slot M.
TEST_CASE("QIDI Box value_t maps tools to slots and names the current tool", "[ams][qidi_box]") {
    helix::test::StartedBackend<AmsBackendQidi> backend;
    fire_vars(backend, json{{"value_t0", "slot3"}, {"value_t1", "slot2"}});
    CHECK(backend.get_system_info().units[0].slots[3].mapped_tool == 0);
    CHECK(backend.get_system_info().units[0].slots[2].mapped_tool == 1);

    fire_vars(backend, json{{"last_load_slot", "slot3"}});
    CHECK(backend.get_current_slot() == 3);
    CHECK(backend.get_current_tool() == 0);
}

// slot<N>=2 and last_load_slot both say what is in the extruder; the aggregate
// wins over a stale state word, and a fault word wins over the aggregate.
TEST_CASE("QIDI Box keeps exactly the seated slot LOADED", "[ams][qidi_box][1199]") {
    helix::test::StartedBackend<AmsBackendQidi> backend;

    // The state word alone says loaded.
    fire_vars(backend, json{{"slot0", 1}, {"slot1", 0}, {"slot2", 2}});
    CHECK(backend.get_slot_info(2).status == SlotStatus::LOADED);
    for (int slot = 0; slot < 4; ++slot) {
        CHECK(backend.slot_is_actively_loaded(slot) == (slot == 2));
    }

    fire_vars(
        backend,
        json{{"slot0", 1}, {"slot1", 1}, {"slot2", 1}, {"slot3", 1}, {"last_load_slot", "slot2"}});
    for (int slot = 0; slot < 4; ++slot) {
        CHECK(backend.get_slot_info(slot).status ==
              (slot == 2 ? SlotStatus::LOADED : SlotStatus::AVAILABLE));
    }
    CHECK(backend.get_current_slot() == 2);
    CHECK(backend.get_current_tool() == 2);
    CHECK(backend.is_filament_loaded());
    CHECK_FALSE(backend.slot_is_actively_loaded(-1));
    CHECK_FALSE(backend.slot_is_actively_loaded(99));

    // A slot-only payload does not demote the seated slot.
    fire_vars(backend, json{{"slot2", 1}});
    CHECK(backend.get_current_slot() == 2);
    CHECK(backend.is_filament_loaded());
    CHECK(backend.get_slot_info(2).status == SlotStatus::LOADED);
    CHECK(backend.slot_is_actively_loaded(2));

    // A tool change moves the stamp.
    fire_vars(backend, json{{"slot2", 1}, {"slot1", 2}, {"last_load_slot", "slot1"}});
    CHECK(backend.get_slot_info(1).status == SlotStatus::LOADED);
    CHECK(backend.slot_is_actively_loaded(1));
    CHECK(backend.get_slot_info(2).status == SlotStatus::AVAILABLE);
    CHECK_FALSE(backend.slot_is_actively_loaded(2));

    // Nothing in the extruder, although slot2 claims it in the same frame.
    fire_vars(backend, json{{"slot2", 2}, {"last_load_slot", "slot-1"}});
    CHECK(backend.get_slot_info(2).status == SlotStatus::AVAILABLE);
    CHECK_FALSE(backend.is_filament_loaded());
    CHECK(backend.get_current_slot() == -1);
    CHECK(backend.get_current_tool() == -1);

    // A faulted seated slot shows the error, not LOADED.
    fire_vars(backend, json{{"slot2", 2}, {"last_load_slot", "slot2"}});
    REQUIRE(backend.get_slot_info(2).status == SlotStatus::LOADED);
    fire_vars(backend, json{{"slot2", -1}});
    CHECK(backend.get_slot_info(2).status == SlotStatus::BLOCKED);
    CHECK_FALSE(backend.slot_is_actively_loaded(2));
}

TEST_CASE("QIDI Box heater and humidity readings land on their own box", "[ams][qidi_box]") {
    helix::test::StartedBackend<AmsBackendQidi> backend;
    fire_vars(backend, json{{"box_count", 2}});
    REQUIRE_FALSE(backend.get_system_info().units[0].environment.has_value());

    backend.fire_status(json{{"aht20_f heater_box1", {{"temperature", 23.0}, {"humidity", 38.7}}}});
    backend.fire_status(json{{"heater_generic heater_box1", {{"temperature", 50.0}}},
                             {"heater_generic heater_box2", {{"temperature", 22.5}}}});
    backend.fire_status(json{{"toolhead", {{"position", json::array({0, 0, 0, 0})}}}});

    const auto info = backend.get_system_info();
    REQUIRE(info.units[0].environment.has_value());
    REQUIRE(info.units[1].environment.has_value());
    CHECK(info.units[0].environment->has_humidity);
    CHECK(info.units[0].environment->humidity_pct == Catch::Approx(38.7).epsilon(0.01));
    CHECK(info.units[0].environment->temperature_c == Catch::Approx(50.0).epsilon(0.01));
    CHECK(info.units[1].environment->temperature_c == Catch::Approx(22.5).epsilon(0.01));
}

// apply_query_response: bootstrap from printer.objects.query result
// on_started() issues a printer.objects.query to fetch the initial state
// of save_variables (and per-box heater objects when they exist). The
// response shape is `{result: {status: {save_variables: {...}, ...}}}`.
// apply_query_response unwraps the result.status envelope and feeds the
// inner object through handle_status, reusing every parser we
// already test.

TEST_CASE("QIDI Box apply_query_response unwraps result.status and parses", "[ams][qidi_box]") {
    helix::test::StartedBackend<AmsBackendQidi> backend;
    fire_vars(backend, json{{"enable_box", 0}});
    REQUIRE_FALSE(backend.get_system_info().units[0].connected);

    json response = json{
        {"result",
         json{
             {"status",
              json{
                  {"save_variables",
                   json{{"variables", json{{"enable_box", 1}, {"box_count", 2}}}}},
              }},
         }},
    };
    QidiBoxTestAccess::apply_query(backend, response);

    auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[0].connected);
    REQUIRE(info.units[1].connected);
    REQUIRE(info.total_slots == 8);
}

// Write-path: always enabled (commands verified vs QIDI firmware, #1030)

// A load heats, EXTRUDER_LOADs the slot by name (value_t mapping is for the
// slicer's T<n> and never changes which slot loads), clears the nozzle and
// cools, unloading a different loaded slot first so the load does not jam on
// it. An unload is the stock M603, or EXTRUDER_UNLOAD on firmware without it.
// change_tool resolves the tool's slot and takes the load path. Global slots
// past the first box address later boxes.
TEST_CASE("QIDI Box write path sends the stock load, unload and mapping commands",
          "[ams][qidi_box][write_path]") {
    using Op = std::function<helix::AmsError(RecordingQidiBackend&)>;
    const std::string load2 = "M109 S250\nEXTRUDER_LOAD SLOT=slot2\nCLEAR_NOZZLE\nM104 S0";
    const std::string unload = "M603 S250\nENABLE_ALL_SENSOR";
    struct Row {
        const char* name;
        json vars;
        bool m603, clear_nozzle;
        Op op;
        const char* sent; // nullptr = refused, nothing sent
    };
    const Row rows[] = {
        {"load into an empty extruder", json::object(), true, true,
         [](auto& b) { return b.load_filament(2); }, load2.c_str()},
        {"load past a tool mapping",
         {{"value_t0", "slot3"}},
         true,
         true,
         [](auto& b) { return b.load_filament(3); },
         "M109 S250\nEXTRUDER_LOAD SLOT=slot3\nCLEAR_NOZZLE\nM104 S0"},
        {"load over another loaded slot",
         {{"last_load_slot", "slot0"}},
         true,
         true,
         [](auto& b) { return b.load_filament(2); },
         "M603 S250\nENABLE_ALL_SENSOR\nM109 S250\nEXTRUDER_LOAD SLOT=slot2\nCLEAR_NOZZLE\nM104 "
         "S0"},
        {"reload the loaded slot",
         {{"last_load_slot", "slot2"}},
         true,
         true,
         [](auto& b) { return b.load_filament(2); },
         load2.c_str()},
        {"load a later box's slot",
         {{"box_count", 2}},
         true,
         true,
         [](auto& b) { return b.load_filament(5); },
         "M109 S250\nEXTRUDER_LOAD SLOT=slot5\nCLEAR_NOZZLE\nM104 S0"},
        {"load without CLEAR_NOZZLE", json::object(), true, false,
         [](auto& b) { return b.load_filament(2); },
         "M109 S250\nEXTRUDER_LOAD SLOT=slot2\nM104 S0"},
        {"unload a slot", json::object(), true, true, [](auto& b) { return b.unload_filament(1); },
         unload.c_str()},
        {"unload the loaded slot",
         {{"last_load_slot", "slot2"}},
         true,
         true,
         [](auto& b) { return b.unload_filament(-1); },
         unload.c_str()},
        {"unload a later box's slot",
         {{"box_count", 2}},
         true,
         true,
         [](auto& b) { return b.unload_filament(5); },
         unload.c_str()},
        {"unload with nothing loaded", json::object(), true, true,
         [](auto& b) { return b.unload_filament(-1); }, nullptr},
        {"unload without M603", json::object(), false, true,
         [](auto& b) { return b.unload_filament(1); },
         "M109 S250\nEXTRUDER_UNLOAD SLOT=slot1\nM104 S0"},
        {"change to tool 3", json::object(), true, true, [](auto& b) { return b.change_tool(3); },
         "M109 S250\nEXTRUDER_LOAD SLOT=slot3\nCLEAR_NOZZLE\nM104 S0"},
        {"change to a tool mapped into a later box",
         {{"box_count", 2}, {"value_t0", "slot5"}},
         true,
         true,
         [](auto& b) { return b.change_tool(0); },
         "M109 S250\nEXTRUDER_LOAD SLOT=slot5\nCLEAR_NOZZLE\nM104 S0"},
        {"map a tool", json::object(), true, true, [](auto& b) { return b.set_tool_mapping(1, 3); },
         "SAVE_VARIABLE VARIABLE=value_t1 VALUE='\"slot3\"'"},
        {"map a tool to a later box's slot",
         {{"box_count", 2}},
         true,
         true,
         [](auto& b) { return b.set_tool_mapping(1, 5); },
         "SAVE_VARIABLE VARIABLE=value_t1 VALUE='\"slot5\"'"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        // A ready, homed printer: the commands go straight out, with no G28 ahead of them.
        MockPrinter printer;
        printer.state.update_from_status(
            json{{"webhooks", {{"state", "ready"}}}, {"toolhead", {{"homed_axes", "xyz"}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        helix::test::StartedBackend<RecordingQidiBackend> backend(&printer.api);
        if (!row.vars.empty())
            fire_vars(backend, row.vars);
        QidiBoxTestAccess::set_fw_caps(backend, row.m603, row.clear_nozzle);
        const auto err = row.op(backend);
        if (row.sent) {
            CHECK(err.success());
            REQUIRE(backend.sent.size() == 1);
            CHECK(backend.sent[0] == row.sent);
        } else {
            CHECK_FALSE(err.success());
            CHECK(backend.sent.empty());
        }
    }
}

// A [multi_color_controller] section (instanced or not) marks the Max 4 box,
// which rejects FORCE_MOVE on its box_stepper (prestonbrown/helixscreen#1083).
TEST_CASE("QIDI Box lane eject follows the printer's config", "[ams][qidi_box][write_path][max4]") {
    const json force_move = json::parse(R"({"force_move":{"enable_force_move":true}})");
    const json force_off = json::parse(R"({"force_move":{"enable_force_move":false}})");
    const json controller = json::parse(R"({"multi_color_controller":{}})");
    const json instanced = json::parse(R"({"multi_color_controller box0":{}})");
    json both = controller;
    both.update(force_move);
    struct Row {
        const char* name;
        json config;
        int box_count;
        int slot;
        bool supported;
        const char* sent; // nullptr when refused
    };
    const std::vector<Row> rows{
        {"no config", json::object(), 1, 0, false, nullptr},
        {"force_move on", force_move, 1, 1, true,
         "FORCE_MOVE STEPPER=\"box_stepper slot1\" VELOCITY=100 DISTANCE=-878"},
        {"force_move off", force_off, 1, 0, false, nullptr},
        {"a slot on a later box", force_move, 2, 5, true,
         "FORCE_MOVE STEPPER=\"box_stepper slot5\" VELOCITY=100 DISTANCE=-878"},
        {"controller", controller, 1, 1, true, "MULTI_COLOR_BOX_UNLOAD SLOT=slot1"},
        {"instanced controller section", instanced, 1, 0, true,
         "MULTI_COLOR_BOX_UNLOAD SLOT=slot0"},
        {"controller beats force_move", both, 1, 2, true, "MULTI_COLOR_BOX_UNLOAD SLOT=slot2"},
        {"controller, bad slot", controller, 1, 99, true, nullptr},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::test::StartedBackend<RecordingQidiBackend> backend;
        fire_vars(backend, json{{"box_count", row.box_count}});
        QidiBoxTestAccess::apply_config_settings(backend, row.config);
        backend.sent.clear();

        CHECK(backend.supports_lane_eject() == row.supported);
        CHECK(backend.eject_lane(row.slot).success() == (row.sent != nullptr));
        CHECK(backend.sent ==
              (row.sent ? std::vector<std::string>{row.sent} : std::vector<std::string>{}));
    }
}

TEST_CASE("QIDI Box eject sliders set the distance and speed lane eject uses",
          "[ams][qidi_box][write_path][device_actions]") {
    // Different QIDI Box variants need different push-out distances (#1041). The
    // stored positive magnitude is negated into the box direction.
    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects(); // idempotent; ensures the subjects hold real values
    const int saved_dist = settings.get_ams_eject_distance();
    const int saved_vel = settings.get_ams_eject_velocity();

    helix::test::StartedBackend<RecordingQidiBackend> backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"force_move", {{"enable_force_move", true}}}});

    const auto sections = backend.get_device_sections();
    REQUIRE(sections.size() == 1);
    const auto actions = backend.get_device_actions();
    REQUIRE(actions.size() == 2);
    for (const auto& a : actions) {
        CHECK(a.type == helix::printer::ActionType::SLIDER);
        CHECK(a.section == sections[0].id);
    }
    const auto shown = [&](int i) {
        return helix::printer::device_action_number(backend.get_device_actions()[i].current_value);
    };

    // The generic setting stores 0 until a value is chosen; the box fills it in.
    settings.set_ams_eject_distance(0);
    settings.set_ams_eject_velocity(0);
    CHECK(shown(0) == 878.0);
    CHECK(shown(1) == 100.0);
    REQUIRE(backend.eject_lane(1).success());
    CHECK(backend.sent.back() ==
          "FORCE_MOVE STEPPER=\"box_stepper slot1\" VELOCITY=100 DISTANCE=-878");

    // A stored value below the box's slider range is raised to it.
    settings.set_ams_eject_distance(50);
    settings.set_ams_eject_velocity(5);
    REQUIRE(backend.eject_lane(1).success());
    CHECK(backend.sent.back() ==
          "FORCE_MOVE STEPPER=\"box_stepper slot1\" VELOCITY=10 DISTANCE=-100");

    // The sliders send float, as the section overlay does.
    backend.sent.clear();
    REQUIRE(backend.execute_device_action("eject_distance", std::any(500.0f)).success());
    REQUIRE(backend.execute_device_action("eject_velocity", std::any(60.0f)).success());
    CHECK(backend.sent.empty());
    CHECK(shown(0) == 500.0);
    REQUIRE(backend.eject_lane(2).success());
    CHECK(backend.sent.back() ==
          "FORCE_MOVE STEPPER=\"box_stepper slot2\" VELOCITY=60 DISTANCE=-500");

    CHECK_FALSE(backend.execute_device_action("eject_distance").success());
    CHECK_FALSE(backend.execute_device_action("eject_nonsense", std::any(1.0f)).success());

    // Restore so sibling tests in this shard see the default eject gcode.
    settings.set_ams_eject_distance(saved_dist);
    settings.set_ams_eject_velocity(saved_vel);
}

TEST_CASE("QIDI Box multi_color_controller dialect loads and unloads through the controller",
          "[ams][qidi_box][write_path][max4]") {
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    QidiBoxTestAccess::apply_config_settings(backend,
                                             json{{"multi_color_controller", json::object()}});
    std::string expected;
    SECTION("a load into an empty extruder") {
        REQUIRE(backend.load_filament(2).success());
        expected = "MULTI_COLOR_LOAD SLOT=slot2";
    }
    SECTION("a load over another slot: the controller swaps it, so no unload goes first") {
        fire_vars(backend, json{{"last_load_slot", "slot0"}});
        REQUIRE(backend.load_filament(2).success());
        expected = "MULTI_COLOR_LOAD SLOT=slot2";
    }
    SECTION("an unload of a named slot") {
        REQUIRE(backend.unload_filament(1).success());
        expected = "MULTI_COLOR_UNLOAD SLOT=slot1";
    }
    SECTION("an unload of the active slot") {
        fire_vars(backend, json{{"last_load_slot", "slot3"}});
        REQUIRE(backend.unload_filament(-1).success());
        expected = "MULTI_COLOR_UNLOAD SLOT=slot3";
    }
    REQUIRE(backend.sent.size() == 1);
    CHECK(backend.sent[0] == expected);
}

// Full-stack integration: on_started actually fires the bootstrap query
// Unit-style tests (above) cover what we DO with response data, but they
// pass nullptr for the Moonraker stack so they don't prove on_started()
// even dispatches the query. This test wires up the full MoonrakerClientMock
// stack and asserts the dispatch happened with the expected method.
//
// One integration test catches the wiring; the unit-style tests cover the
// dense behaviour. Both have a job.

TEST_CASE("QIDI Box on_started dispatches printer.objects.query (integration)",
          "[ams][qidi_box][integration]") {
    MockPrinter mock_printer;
    auto& client = mock_printer.client;
    auto& api = mock_printer.api;

    AmsBackendQidi backend(&api, &client);
    REQUIRE(client.last_send_method().empty());

    auto err = backend.start();
    REQUIRE(err.success());

    // start() calls on_started() which must dispatch printer.objects.query.
    // last_send_method() is captured synchronously inside the mock so we can
    // assert before draining the deferred response callback.
    REQUIRE(client.last_send_method() == "printer.objects.query");
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

TEST_CASE("QIDI Box write-path rejects out-of-range slot/tool indices",
          "[ams][qidi_box][write_path]") {
    helix::test::StartedBackend<RecordingQidiBackend> backend;
    CHECK_FALSE(backend.load_filament(-1).success());
    CHECK_FALSE(backend.load_filament(99).success());
    CHECK_FALSE(backend.unload_filament(99).success());
    CHECK_FALSE(backend.change_tool(-1).success());
    CHECK_FALSE(backend.set_tool_mapping(-1, 0).success());
    CHECK_FALSE(backend.set_tool_mapping(0, 99).success());
    CHECK(backend.sent.empty());
}

// is_tool_change reflects through to AmsAction
// box_extras.py sets save_variables.is_tool_change=1 while
// _BOX_CHANGE_FILAMENT is running, clears it on completion. Map this
// onto AmsAction so the UI shows an in-flight indicator.

TEST_CASE("QIDI Box is_tool_change shows LOADING while set and IDLE once cleared",
          "[ams][qidi_box]") {
    helix::test::StartedBackend<AmsBackendQidi> backend;
    REQUIRE(backend.get_system_info().action == AmsAction::IDLE);
    fire_vars(backend, json{{"is_tool_change", 1}});
    REQUIRE(backend.get_system_info().action == AmsAction::LOADING);

    fire_vars(backend, json{{"is_tool_change", 0}});

    REQUIRE(backend.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("QIDI Box drying_state end_time drives the remaining and derived total minutes",
          "[ams][qidi_box][dryer]") {
    const auto dryer_at = [](std::time_t now, int dry_state, int end_time) {
        AmsBackendQidi backend(nullptr, nullptr);
        QidiBoxTestAccess::set_clock(backend, [now] { return now; });
        QidiBoxTestAccess::apply_box_extras(
            backend,
            json{{"box_drying_state",
                  json{{"box1", json{{"dry_state", dry_state}, {"end_time", end_time}}}}}});
        return QidiBoxTestAccess::get_dryer(backend);
    };
    const DryerInfo running = dryer_at(1000, 1, 2800);
    CHECK(running.active);
    CHECK(running.remaining_min == 30);
    const DryerInfo past = dryer_at(5000, 0, 2800);
    CHECK_FALSE(past.active);
    CHECK(past.remaining_min == 0);
    // Started outside HelixScreen, with no commanded duration: the ring starts full.
    const DryerInfo external = dryer_at(1000, 1, 4600);
    CHECK(external.duration_min == 60);
    CHECK(external.get_progress_pct() == 0);
}
