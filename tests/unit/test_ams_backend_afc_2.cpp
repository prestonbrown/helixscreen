// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_settings.h"
#include "ui_callback_helpers.h"
#include "ui_insert_notice.h"
#include "ui_language_refresh.h"
#include "ui_panel_filament.h"
#include "ui_print_select_detail_view.h"
#include "ui_print_start_controller.h"
#include "ui_test_utils.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "../test_helpers/filament_accounting_cases.h"
#include "afc_config_manager.h"
#include "afc_defaults.h"
#include "ams_backend_afc.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "ams_step_model.h"
#include "ams_tool_topology.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "error_event.h"
#include "filament_insert_watcher.h"
#include "filament_mapper.h"
#include "filament_op_execute.h"
#include "filament_op_router.h"
#include "filament_slot_override_store.h"
#include "gcode_footer_summary.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl_ui_test_fixture.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "preflight_validator.h"
#include "print_start_inputs.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/config_dir_guard.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/mock_printer.h"
#include "test_helpers/print_select_detail_view_test_access.h"
#include "test_helpers/print_start_controller_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/scoped_cache_dir.h"
#include "test_helpers/scoped_language.h"
#include "test_helpers/seeded_override.h"
#include "test_helpers/update_queue_test_access.h"
#include "tools_used_cache.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

using helix::test::AfcFourRunningLanes;
using helix::test::discover_afc;
using helix::test::has_action;
using helix::test::StaleFaultRig;

TEST_CASE("AFC message sets the operation detail, and an error one raises EVENT_ERROR",
          "[ams][afc][message][phase1]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.install_event_tracker();

    helper.feed_afc_state({{"message", {{"message", "Loading T1"}, {"type", "info"}}}});
    CHECK(helper.get_operation_detail().find("Loading T1") != std::string::npos);

    helper.feed_afc_state(
        {{"message", {{"message", "AFC Error: lane1 failed to load"}, {"type", "error"}}}});
    REQUIRE(helper.has_event(AmsBackend::kEventError));
    CHECK(helper.get_event_data(AmsBackend::kEventError).find("lane1 failed to load") !=
          std::string::npos);
}

TEST_CASE("AFC bowden slider takes its value and range from afc_bowden_length",
          "[ams][afc][hub][device_actions][phase2]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_discovered_lanes({"lane1", "lane2", "lane3", "lane4"}, {"Turtle_1"});
    helper.feed_afc_hub("Turtle_1", {{"state", false}, {"afc_bowden_length", 1285.0}});

    const auto actions = helper.get_device_actions();
    const auto it = std::find_if(actions.begin(), actions.end(),
                                 [](const auto& a) { return a.id == "bowden_length"; });
    REQUIRE(it != actions.end());
    CHECK(std::any_cast<float>(it->current_value) == Catch::Approx(1285.0f));
    CHECK(it->max_value >= 1285.0f);
}

// The AFC_stepper fields a real lane publishes land on its lane sensors.
TEST_CASE("AFC stepper fields land on the lane sensors", "[ams][afc][stepper][phase2]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    helper.feed_afc_stepper("lane1", {{"prep", true},
                                      {"load", true},
                                      {"buffer_status", "Advancing"},
                                      {"filament_status", "Ready"},
                                      {"filament_status_led", "#00ff00"},
                                      {"dist_hub", 200.0}});

    auto sensors = helper.get_lane_sensors(0);
    CHECK(sensors.prep);
    CHECK(sensors.load);
    CHECK(sensors.buffer_status == "Advancing");
    CHECK(sensors.filament_status == "Ready");
    CHECK(sensors.dist_hub == Catch::Approx(200.0f));
}

TEST_CASE("AFC global quiet_mode and led_state follow the AFC object",
          "[ams][afc][global][phase2]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    helper.feed_afc_state({{"quiet_mode", false}, {"led_state", true}});
    CHECK_FALSE(helper.get_quiet_mode());
    CHECK(helper.get_led_state());

    helper.feed_afc_state({{"quiet_mode", true}, {"led_state", false}});
    CHECK(helper.get_quiet_mode());
    CHECK_FALSE(helper.get_led_state());
}

// Device actions that are one AFC command each. The toggles send the opposite of
// the state AFC last reported. AFC_QUIET_MODE's ENABLE defaults to the current
// value (AFC.py v1.2.0:934-953), so the bare command does nothing.
TEST_CASE("AFC device actions send their AFC command", "[ams][afc][device_actions][phase3]") {
    struct Row {
        const char* action;
        const char* state_key; // AFC state fed first, nullptr = none
        bool state;
        const char* gcode;
        bool per_lane = false; // one command per lane, so only its name is fixed
    };
    const Row rows[] = {
        {"test_lanes", nullptr, false, "AFC_TEST_LANES"},
        {"change_blade", nullptr, false, "AFC_CHANGE_BLADE"},
        {"park", nullptr, false, "AFC_PARK"},
        {"brush", nullptr, false, "AFC_BRUSH"},
        {"reset_motor", nullptr, false, "AFC_RESET_MOTOR_TIME", true},
        {"led_toggle", "led_state", false, "TURN_ON_AFC_LED"},
        {"led_toggle", "led_state", true, "TURN_OFF_AFC_LED"},
        {"quiet_mode", "quiet_mode", false, "AFC_QUIET_MODE ENABLE=1"},
        {"quiet_mode", "quiet_mode", true, "AFC_QUIET_MODE ENABLE=0"},
    };
    for (const Row& r : rows) {
        DYNAMIC_SECTION(r.action << (r.state ? " (on)" : "")) {
            AmsBackendAfcTestHelper helper;
            helper.initialize_test_lanes_with_slots(4);
            if (r.state_key) {
                helper.feed_afc_state({{r.state_key, r.state}});
            }

            auto result = helper.execute_device_action(r.action);

            CHECK(result.success());
            CHECK(
                (r.per_lane ? helper.has_gcode_starting_with(r.gcode) : helper.has_gcode(r.gcode)));
            if (!r.per_lane) {
                CHECK(helper.captured_gcodes.size() == 1);
            }
        }
    }
}

// AFC_TOOLHEAD_CALIBRATION is a Python-registered command, so it never appears in
// the objects list; printer.gcode.help is the only place a client can see it.
TEST_CASE("AFC toolhead calibration action follows printer.gcode.help",
          "[ams][afc][device_actions]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    SECTION("hidden before the help reply arrives") {
        CHECK_FALSE(has_action(helper.get_device_actions(), "toolhead_calibration"));
        // The id is handled either way; only the list says whether it may run.
        CHECK(helper.execute_device_action("toolhead_calibration").result ==
              AmsResult::NOT_SUPPORTED);
        CHECK_FALSE(helper.has_gcode("AFC_TOOLHEAD_CALIBRATION"));
    }

    SECTION("shown in the toolhead section when AFC lists the command") {
        nlohmann::json reply = {
            {"jsonrpc", "2.0"},
            {"result",
             {{"AFC_CALIBRATION", "open the calibration menu"},
              {"AFC_TOOLHEAD_CALIBRATION", "Open the toolhead variable calibration menu"}}}};
        REQUIRE(AfcTestAccess::apply_gcode_help_response(helper, reply));

        const auto actions = helper.get_device_actions();
        const auto it = std::find_if(actions.begin(), actions.end(),
                                     [](const auto& a) { return a.id == "toolhead_calibration"; });
        REQUIRE(it != actions.end());
        CHECK(it->section == "toolhead");
        CHECK(it->enabled);
        REQUIRE(helper.execute_device_action("toolhead_calibration").success());
        CHECK(helper.has_gcode("AFC_TOOLHEAD_CALIBRATION"));
    }

    SECTION("hidden when AFC predates the command") {
        nlohmann::json reply = {{"jsonrpc", "2.0"},
                                {"result", {{"AFC_CALIBRATION", "open the calibration menu"}}}};
        REQUIRE(AfcTestAccess::apply_gcode_help_response(helper, reply));
        CHECK_FALSE(has_action(helper.get_device_actions(), "toolhead_calibration"));
    }

    SECTION("a malformed reply changes nothing") {
        CHECK_FALSE(AfcTestAccess::apply_gcode_help_response(
            helper, nlohmann::json{{"result", "AFC_TOOLHEAD_CALIBRATION"}}));
        CHECK_FALSE(has_action(helper.get_device_actions(), "toolhead_calibration"));
    }
}

// AFC has one reset command; recover() and reset() differ only in the UI's text.
TEST_CASE("AFC recover and reset both send AFC_RESET", "[ams][afc][recovery][phase4]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    for (const bool recover : {true, false}) {
        CAPTURE(recover);
        helper.clear_captured_gcodes();
        CHECK((recover ? helper.recover() : helper.reset()).success());
        CHECK(helper.has_gcode("AFC_RESET"));
    }
}

// AFC_LANE_RESET names the lane by its AFC name; a slot outside the discovered
// lanes is refused, and so is any lane while the backend is not running.
TEST_CASE("AFC recover_lane_position sends AFC_LANE_RESET for a valid lane",
          "[ams][afc][recovery][phase4]") {
    AmsBackendAfcTestHelper helper;
    helper.set_running(true);
    // With no lanes yet, the suggestion must not claim a lane 1 exists.
    const AmsError none = helper.recover_lane_position(0);
    CHECK(none.result == AmsResult::INVALID_SLOT);
    CHECK(none.suggestion == "Select a valid number");

    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(false);
    CHECK(helper.recover_lane_position(0).result == AmsResult::NOT_CONNECTED);
    helper.set_running(true);
    for (int slot : {99, 4, -1}) {
        CAPTURE(slot);
        CHECK(helper.recover_lane_position(slot).result == AmsResult::INVALID_SLOT);
    }
    REQUIRE(helper.captured_gcodes.empty());
    for (const auto& [slot, gcode] :
         {std::pair{0, "AFC_LANE_RESET LANE=lane1"}, std::pair{2, "AFC_LANE_RESET LANE=lane3"}}) {
        CAPTURE(gcode);
        CHECK(helper.recover_lane_position(slot).success());
        CHECK(helper.has_gcode(gcode));
    }
}

TEST_CASE_METHOD(AfcFourRunningLanes,
                 "AFC set_tool_mapping refuses a lane past the discovered range",
                 "[ams][afc][slot_index]") {
    CHECK(helper.set_tool_mapping(0, 4).result == AmsResult::INVALID_SLOT);
    CHECK(helper.set_tool_mapping(0, -2).result == AmsResult::INVALID_SLOT);
}

TEST_CASE("Z-Mod's lane-picking shim offers no remap and sends no SET_MAP",
          "[ams][afc][tool_mapping]") {
    AmsBackendAfcTestHelper helper;
    discover_afc(helper, /*afclite=*/true);
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);

    CHECK(helper.get_remap_strategy() == AmsBackend::RemapStrategy::None);
    CHECK_FALSE(helix::printer::can_remap(helper));
    CHECK_FALSE(helix::printer::can_write_mapping_table(helper));

    CHECK(helper.set_tool_mapping(0, 1).result == AmsResult::NOT_SUPPORTED);

    SlotInfo info;
    info.mapped_tool = 2;
    helix::test::apply_edit(helper, 0, info);

    CHECK_FALSE(helper.has_gcode_starting_with("SET_MAP "));
}

TEST_CASE("Z-Mod's lane-picking shim leaves every lane to the print",
          "[ams][afc][tool_mapping][filament_mapping][preflight]") {
    helix::test::RegisteredBackend<AmsBackendAfcTestHelper> reg;
    AmsBackendAfcTestHelper& helper = *reg;
    discover_afc(helper, /*afclite=*/true);
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(helper.firmware_picks_lanes_at_print());
    const auto routing = helper.firmware_default_routing();
    CHECK(routing.chosen_at_print);
    CHECK(routing.head(0) == -1);

    helix::GcodeToolInfo t0{};
    t0.tool_index = 0;
    t0.color_known = false;
    auto& ams = AmsState::instance();
    const auto seed = ams.seed_tool_mappings({t0}, ams.collect_available_slots());
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].is_auto);
    CHECK(seed[0].mapped_slot == -1);
    CHECK_FALSE(helix::file_preflight({t0}, seed, false).has_block());
}

TEST_CASE("AFC without the shim routes by its own lane map and remaps natively",
          "[ams][afc][tool_mapping]") {
    AmsBackendAfcTestHelper helper;
    discover_afc(helper, /*afclite=*/false);
    CHECK_FALSE(helper.firmware_picks_lanes_at_print());
    CHECK_FALSE(helper.firmware_default_routing().chosen_at_print);

    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    CHECK(helper.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
    CHECK(helper.set_tool_mapping(0, 1).success());
    CHECK(helper.has_gcode("SET_MAP LANE=lane2 MAP=T0"));
}

// AFC_LANE_RESET opens with an unconditional 50 mm retract (#1187), so a wrong
// offer moves a seated lane past its own load switch. Upstream's toolhead guard
// falls through (AFC-Klipper-Add-On#803), so ours is what stops a retract with
// the extruder gripping. One hub sensor serves every lane and loaded_to_hub is
// latched at prep, so only the lane AFC names may be offered (#1182).
TEST_CASE("AFC offers a lane reset only on the named lane with every condition met",
          "[ams][afc][recovery]") {
    using H = AmsBackendAfcTestHelper;
    struct Row {
        const char* name;
        std::function<void(H&)> change;
        int offered; // -1 = no lane
    };
    const Row rows[] = {
        {"every condition met", [](H&) {}, 0},
        {"another lane named", [](H& h) { h.set_active_load_lane("lane2"); }, 1},
        {"no lane named", [](H& h) { h.set_active_load_lane(""); }, -1},
        {"hub sensor clear", [](H& h) { h.set_hub_sensor("Turtle_1", false); }, -1},
        {"routed direct", [](H& h) { h.set_lane_hub_routing("lane1", "direct"); }, -1},
        {"load switch clear", [](H& h) { h.set_lane_load_sensor(0, false); }, -1},
        {"tool_start triggered", [](H& h) { h.set_tool_start_sensor(true); }, -1},
        {"tool_end triggered", [](H& h) { h.set_tool_end_sensor(true); }, -1},
        {"AFC.current_load names a lane", [](H& h) { h.set_toolhead_lane("lane1"); }, -1},
        // AFC persists a lane's tool_loaded, so it outlives AFC.current.
        {"a lane reports tool_loaded",
         [](H& h) { h.get_mutable_slot(2)->status = SlotStatus::LOADED; }, -1},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        H helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_running(true);
        for (const char* lane : {"lane1", "lane2", "lane3", "lane4"}) {
            helper.set_lane_hub_routing(lane, "Turtle_1");
        }
        helper.set_hub_sensor("Turtle_1", true);
        for (int i = 0; i < 4; ++i) {
            helper.set_lane_load_sensor(i, true);
            helper.set_lane_loaded_to_hub(i, true);
        }
        helper.set_active_load_lane("lane1");
        r.change(helper);
        for (int i = 0; i < 4; ++i) {
            CAPTURE(i);
            CHECK(helper.can_recover_lane_position(i) == (i == r.offered));
        }
    }
}

TEST_CASE("AFC failed load attributes its lane and loads nothing", "[ams][afc][recovery]") {
    // A failed TOOL_LOAD leaves AFC.current_lane naming the lane it worked on
    // while current_load stays null. The lane is attributed for recovery, and
    // nothing reads as loaded at the toolhead.
    //
    // Driven through feed_afc_state() on purpose: with set_active_load_lane()
    // the derivation never runs and this test cannot fail.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    helper.set_lane_hub_routing("lane1", "Turtle_1");
    helper.set_hub_sensor("Turtle_1", true);
    helper.set_lane_load_sensor(0, true);

    // A failed TOOL_LOAD: AFC names the lane it was working, the toolhead never
    // received anything, so current_load stays null.
    helper.feed_afc_state({{"current_lane", "lane1"}, {"current_load", nullptr}});

    REQUIRE(helper.get_active_load_lane() == "lane1");
    REQUIRE(helper.get_toolhead_lane().empty());
    CHECK_FALSE(helper.get_system_info().filament_loaded);
    CHECK(helper.get_system_info().current_slot == -1);
    REQUIRE(helper.can_recover_lane_position(0)); // recovery still offered
}

// AFC clears current_loading only when a toolchange succeeds (AFC_lane.py:1526,
// :1545), so after a failure the name stays latched. Attributed recovery
// outranks Eject, so a latched name must not count as attribution or the jam
// takes Eject away. The reset stays offered: the name still picks the right lane.
TEST_CASE("AFC attributes recovery only to a lane it is working or has faulted",
          "[ams][afc][recovery][eject]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    for (const char* lane : {"lane1", "lane2", "lane3", "lane4"}) {
        helper.set_lane_hub_routing(lane, "Turtle_1");
    }
    helper.set_hub_sensor("Turtle_1", true);
    for (int i = 0; i < 4; ++i) {
        helper.set_lane_load_sensor(i, true);
    }
    helper.test_parse_afc_state({{"current_lane", "lane2"}, {"current_state", "Loading"}});

    for (const auto& [state, attributed] :
         {std::pair{"Loading", true}, std::pair{"Error", true}, std::pair{"Idle", false}}) {
        CAPTURE(state);
        helper.test_parse_afc_state({{"current_state", state}});
        REQUIRE(helper.get_active_load_lane() == "lane2");
        CHECK(helper.lane_recovery_is_attributed() == attributed);
        CHECK(helper.can_recover_lane_position(1));
    }

    // A re-init drops lane2 from the registry: its leftover name matches no lane.
    helper.test_parse_afc_state({{"current_state", "Loading"}});
    REQUIRE(helper.lane_recovery_is_attributed());
    helper.initialize_test_lanes_with_slots(1);
    helper.set_lane_load_sensor(0, true);
    REQUIRE(helper.get_active_load_lane() == "lane2");
    CHECK_FALSE(helper.lane_recovery_is_attributed());
    CHECK_FALSE(helper.can_recover_lane_position(0));
}

// Status updates are deltas: an absent lane key is "unchanged", a null clears.
TEST_CASE("AFC active_load_lane_ follows the lane keys of each delta", "[ams][afc][recovery]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    REQUIRE(helper.get_active_load_lane().empty());

    helper.feed_afc_state({{"current_load", "lane2"}, {"current_state", "Idle"}});
    REQUIRE(helper.get_active_load_lane() == "lane2");
    helper.feed_afc_state({{"current_toolchange", 3}});
    CHECK(helper.get_active_load_lane() == "lane2");
    helper.feed_afc_state({{"message", {{"message", "some notice"}, {"type", "info"}}}});
    CHECK(helper.get_active_load_lane() == "lane2");
    helper.feed_afc_state({{"current_load", nullptr}, {"current_state", "Idle"}});
    CHECK(helper.get_active_load_lane().empty());
    helper.feed_afc_state({{"current_lane", "lane1"}, {"current_state", "Idle"}});
    CHECK(helper.get_active_load_lane() == "lane1");
}

// AFC_RESET leaves printer.AFC.message in place, so clearing sends both
// commands, from IDLE too. Neither is per lane.
TEST_CASE("AFC clear_fault sends RESET_FAILURE and AFC_CLEAR_MESSAGE", "[ams][afc][recovery]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    for (const int slot : {0, -1}) {
        CAPTURE(slot);
        helper.clear_captured_gcodes();
        CHECK(helper.clear_fault(slot).success());
        CHECK(helper.has_gcode("RESET_FAILURE"));
        CHECK(helper.has_gcode("AFC_CLEAR_MESSAGE"));
    }
}

TEST_CASE("AFC clears the fault only after a successful reset of the faulted lane",
          "[ams][afc][recovery][stale_fault]") {
    const char* ok = "// lane3 reset to hub, take necessary action";
    struct Row {
        const char* name;
        const char* faulted; // moves the fault to this lane, nullptr = lane3
        const char* console; // nullptr = no verdict
        bool cleared_meanwhile;
        bool clears;
    };
    const Row rows[] = {
        {"success", nullptr, ok, false, true},
        {"failure line", nullptr, "!! 'lane3' failed to reset to hub", false, false},
        {"wrong-lane failure line", nullptr,
         "!! 'lane3' failed to reset to hub, load switch became false during reset", false, false},
        {"no verdict at all", nullptr, nullptr, false, false},
        {"another lane's success", nullptr, "// lane1 reset to hub, take necessary action", false,
         false},
        {"the fault is on another lane", "lane1", ok, false, false},
        {"the fault cleared during the reset", nullptr, ok, true, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        StaleFaultRig rig;
        if (row.faulted) {
            rig.helper.feed_afc_state({{"current_lane", row.faulted}});
        }
        REQUIRE(rig.helper.recover_lane_position(2).success());
        REQUIRE(rig.helper.has_gcode("AFC_LANE_RESET LANE=lane3"));
        REQUIRE(rig.console_watched());
        if (row.console) {
            rig.console(row.console);
        }
        if (row.cleared_meanwhile) {
            rig.helper.feed_afc_state({{"current_state", "Idle"}, {"error_state", false}});
        }
        REQUIRE_FALSE(rig.helper.has_gcode("RESET_FAILURE"));
        REQUIRE(rig.helper.pending_gcode_complete);
        rig.helper.pending_gcode_complete();

        CHECK(rig.helper.has_gcode("RESET_FAILURE") == row.clears);
        CHECK(rig.helper.has_gcode("AFC_CLEAR_MESSAGE") == row.clears);
        CHECK_FALSE(rig.console_watched());
    }
}

TEST_CASE("AFC offers a fault clear on the faulted lane only while nothing is in flight",
          "[ams][afc][recovery][stale_fault]") {
    StaleFaultRig rig;
    auto& h = rig.helper;

    REQUIRE(h.has_clearable_fault(2));
    REQUIRE_FALSE(h.has_clearable_fault(0));
    REQUIRE_FALSE(h.has_clearable_fault(99));

    SECTION("a lane AFC marks Error is clearable too") {
        h.feed_afc_stepper("lane2", {{"status", "Error"}});
        REQUIRE(h.has_clearable_fault(1));
    }

    SECTION("not while the lane reset is in flight") {
        REQUIRE(h.recover_lane_position(2).success());
        REQUIRE_FALSE(h.has_clearable_fault(2));

        SECTION("back once it completes") {
            h.pending_gcode_complete();
        }
        SECTION("back once it errors") {
            MoonrakerError err;
            err.type = MoonrakerErrorType::TIMEOUT;
            h.pending_gcode_error(err);
            REQUIRE_FALSE(rig.console_watched());
        }
        REQUIRE(h.has_clearable_fault(2));
    }

    SECTION("not once AFC leaves its error state") {
        h.feed_afc_state({{"current_state", "Idle"}, {"error_state", false}});
        REQUIRE_FALSE(h.has_clearable_fault(2));
    }

    // RESET_FAILURE clears error_state but never a lane's own status.
    SECTION("kept on a lane still marked Error after error_state clears") {
        h.feed_afc_stepper("lane3", {{"status", "Error"}});
        h.feed_afc_state({{"current_state", "Idle"}, {"error_state", false}});
        REQUIRE(h.get_slot_info(2).error.has_value());
        REQUIRE(h.has_clearable_fault(2));
    }

    // A load failing outside a print marks the lane and never raises error_state.
    SECTION("a lane that failed outside an error state is marked") {
        h.feed_afc_state({{"current_state", "Idle"}, {"error_state", false}});
        h.feed_afc_stepper("lane2", {{"status", "Error"}});
        REQUIRE(h.get_slot_info(1).error.has_value());
        REQUIRE(h.has_clearable_fault(1));
    }
}

TEST_CASE("AFC places a lane's fault at the sensor its later sentence names",
          "[ams][afc][fault][sensor]") {
    // The lane's Error status can land a frame before handle_lane_failure's sentence.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.feed_afc_stepper("lane2", {{"status", "Error"}});
    helper.feed_afc_stepper("lane3", {{"status", "Error"}});
    REQUIRE(helper.get_slot_info(1).error.has_value());
    CHECK(helper.get_slot_info(1).error->sensor == LaneSensor::NONE);

    helper.feed_afc_state(
        {{"message",
          {{"message", "lane2 Current lane not loaded, LOAD TRIGGER NOT TRIGGERED"},
           {"type", "error"}}}});
    REQUIRE(helper.get_slot_info(1).error.has_value());
    CHECK(helper.get_slot_info(1).error->sensor == LaneSensor::LOAD);
    // Another faulted lane takes no sensor from lane2's sentence.
    REQUIRE(helper.get_slot_info(2).error.has_value());
    CHECK(helper.get_slot_info(2).error->sensor == LaneSensor::NONE);
}

namespace {

/// A Box Turtle (lane0, lane1) beside an OpenAMS (lane2, lane3), whose lanes have no prep
/// switch (AFC_lane.py's ONLY_LOAD_TYPES).
void feed_turtle_beside_openams(AmsBackendAfcTestHelper& helper) {
    helper.initialize_test_lanes_zero_based(4);
    helper.initialize_slots_from_discovery();
    nlohmann::json afc_state;
    afc_state["units"] = nlohmann::json::array({"Box_Turtle Turtle_1", "OpenAMS AMS_1"});
    afc_state["lanes"] = nlohmann::json::array({"lane0", "lane1", "lane2", "lane3"});
    afc_state["extruders"] = nlohmann::json::array({"extruder"});
    helper.feed_afc_state(afc_state);
    nlohmann::json params;
    params["AFC_BoxTurtle Turtle_1"] = {{"lanes", {"lane0", "lane1"}},
                                        {"extruders", {"extruder"}},
                                        {"hubs", {"Turtle_1"}},
                                        {"buffers", nlohmann::json::array()}};
    params["AFC_OpenAMS AMS_1"] = {{"lanes", {"lane2", "lane3"}},
                                   {"extruders", {"extruder"}},
                                   {"hubs", {"Hub_1"}},
                                   {"buffers", nlohmann::json::array()}};
    helper.feed_status_update(params);
    REQUIRE(helper.get_unit_infos().size() == 2);
}

} // namespace

TEST_CASE("AFC's runout sentence on a unit without prep switches lights the load sensor",
          "[ams][afc][fault][sensor][prep]") {
    // AFC_lane.py raises "Runout triggered for lane <name>" from handle_prep_runout, and from
    // handle_load_runout on a unit whose lanes have no prep switch.
    AmsBackendAfcTestHelper helper;
    feed_turtle_beside_openams(helper);

    const auto runout = [&](const std::string& lane) {
        helper.feed_afc_stepper(lane, {{"status", "Error"}});
        helper.feed_afc_state(
            {{"message",
              {{"message", "Runout triggered for lane " + lane +
                               " and runout lane is not setup to switch to another lane.\n"
                               "Please manually load next spool into toolhead and then hit "
                               "resume to continue."},
               {"type", "error"}}}});
    };

    SECTION("a Box Turtle lane runs out at its prep switch") {
        runout("lane1");
        REQUIRE(helper.get_slot_info(1).error.has_value());
        CHECK(helper.get_slot_info(1).error->sensor == LaneSensor::PREP);
    }
    SECTION("an OpenAMS lane runs out at its load switch") {
        runout("lane3");
        REQUIRE(helper.get_slot_info(3).error.has_value());
        CHECK(helper.get_slot_info(3).error->sensor == LaneSensor::LOAD);
    }
}

TEST_CASE("AFC draws a prep sensor only on lanes of a unit with prep switches",
          "[ams][afc][sensor][prep]") {
    AmsBackendAfcTestHelper helper;
    feed_turtle_beside_openams(helper);
    CHECK(helper.slot_has_prep_sensor(0));
    CHECK(helper.slot_has_prep_sensor(1));
    CHECK_FALSE(helper.slot_has_prep_sensor(2));
    CHECK_FALSE(helper.slot_has_prep_sensor(3));
    CHECK_FALSE(helper.slot_has_prep_sensor(4));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "AFC opens the editor on a spool inserted in a lane without a prep switch",
                 "[ams][afc][insert_watcher][prep]") {
    helix::ui::reset_insert_offers_for_test();
    AmsBackendAfcTestHelper helper;
    feed_turtle_beside_openams(helper);
    FilamentInsertWatcher watcher(nullptr);
    FilamentInsertContext ctx;
    ctx.setting_enabled = true;

    helper.feed_afc_stepper("lane3", {{"status", "None"}, {"load", false}});
    REQUIRE(watcher.judge_lanes(helper, ctx) == -1);
    helper.feed_afc_stepper("lane3", {{"status", "Loaded"}, {"load", true}});
    CHECK(watcher.judge_lanes(helper, ctx) == 3);
}

TEST_CASE("AFC clearing a fault drops the lane's stale Error marking",
          "[ams][afc][recovery][stale_fault][slow]") {
    StaleFaultRig rig;
    auto& h = rig.helper;
    h.feed_afc_stepper("lane3", {{"status", "Error"}});
    REQUIRE(h.get_slot_info(2).error.has_value());

    REQUIRE(h.clear_fault(2).success());
    REQUIRE(h.has_gcode("RESET_FAILURE"));

    SECTION("a refused RESET_FAILURE keeps the marking") {
        REQUIRE(h.get_slot_info(2).error.has_value());
        REQUIRE(h.has_clearable_fault(2));
    }
    SECTION("an accepted one retires it until the lane fails again") {
        // AFC answers RESET_FAILURE with error_state false and no lane status delta.
        h.accept_notify_gcode();
        h.feed_afc_state({{"current_state", "Idle"}, {"error_state", false}});
        h.feed_afc_stepper("lane3", {{"prep", true}});

        REQUIRE_FALSE(h.get_slot_info(2).error.has_value());
        REQUIRE_FALSE(h.has_clearable_fault(2));

        SECTION("the lane failing again outside a print brings it back") {
            // handle_lane_failure(pause=False): status stays Error (no delta) and
            // error_state never rises. Only the new message says so.
            h.feed_afc_state({{"message", {{"message", ""}, {"type", ""}}}});
            h.feed_afc_state(
                {{"message",
                  {{"message", "lane3 Current lane not loaded, LOAD TRIGGER NOT TRIGGERED"},
                   {"type", "error"}}}});
            REQUIRE(h.get_slot_info(2).error.has_value());
            REQUIRE(h.has_clearable_fault(2));
            CHECK(h.get_slot_info(2).error->sensor == LaneSensor::LOAD);
        }
        SECTION("a new error naming no lane brings every acknowledged lane back") {
            h.feed_afc_state(
                {{"message", {{"message", "AFC could not home the selector"}, {"type", "error"}}}});
            REQUIRE(h.get_slot_info(2).error.has_value());
        }
        SECTION("a new error naming another lane leaves this one cleared") {
            h.feed_afc_state(
                {{"message",
                  {{"message", "lane1 Current lane not loaded, LOAD TRIGGER NOT TRIGGERED"},
                   {"type", "error"}}}});
            REQUIRE_FALSE(h.get_slot_info(2).error.has_value());
        }

        SECTION("a new AFC error brings the marking back") {
            h.feed_afc_state({{"current_state", "Error"}, {"error_state", true}});
            REQUIRE(h.get_slot_info(2).error.has_value());
        }
        SECTION("the lane failing again after moving on brings it back") {
            h.feed_afc_stepper("lane3", {{"status", "Tooled"}});
            h.feed_afc_stepper("lane3", {{"status", "Error"}});
            REQUIRE(h.get_slot_info(2).error.has_value());
        }
    }
}

TEST_CASE("AFC retires the stale marking once Moonraker accepts RESET_FAILURE",
          "[ams][afc][recovery][stale_fault]") {
    // The production execute path, over a client that accepts every script.
    get_printer_state().set_klippy_state_sync(helix::KlippyState::READY);
    helix::test::WiredBackend<AmsBackendAfc> afc;
    afc.wire().respond_to("printer.gcode.script", "ok");
    afc.set_discovered_lanes({"lane1", "lane2", "lane3"}, {});
    REQUIRE(afc.start().success());
    // Start's config fetches (each failure retried once) settle before the reset is timed.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    afc.fire_status({{"AFC", {{"current_state", "Error"}, {"error_state", true}}},
                     {"AFC_stepper lane3", {{"status", "Error"}}}});
    REQUIRE(afc.get_slot_info(2).error.has_value());

    int changed = 0;
    const size_t scripts = afc.wire().fake_client().rpc_count("printer.gcode.script");
    afc.set_event_callback([&changed](const std::string& event, const std::string&) {
        changed += event == helix::AmsBackend::EVENT_STATE_CHANGED;
    });
    REQUIRE(afc.clear_fault(2).success());
    REQUIRE(afc.wire().fake_client().rpc_count("printer.gcode.script") > scripts);
    changed = 0;
    helix::ui::UpdateQueue::instance().drain(); // the acceptance retires the marking
    CHECK(changed == 1);
    afc.set_event_callback(nullptr);
    afc.fire_status({{"AFC", {{"current_state", "Idle"}, {"error_state", false}}}});
    CHECK_FALSE(afc.get_slot_info(2).error.has_value());
}

TEST_CASE("AFC drops the console watch when the backend stops mid-reset",
          "[ams][afc][recovery][stale_fault]") {
    StaleFaultRig rig;
    REQUIRE(rig.helper.recover_lane_position(2).success());
    REQUIRE(rig.console_watched());

    rig.helper.stop();
    REQUIRE_FALSE(rig.console_watched());
}

TEST_CASE("AFC drains a session's worth of accumulated messages", "[ams][afc][recovery]") {
    // AFC's message_queue only ever grows on its own: one entry per
    // AFC_logger.error()/.warning() call, and neither reset_failure() nor
    // AFC_RESUME pops anything. A session therefore accumulates warnings and
    // resolved errors ahead of the actionable one — the reported case was depth
    // 4 behind a per-print-start SET_AFC_TOOLCHANGES deprecation warning
    // (#1186). The stopping condition must be an empty queue, not a fixed
    // count: whatever a short budget truncates survives to become the next
    // session's stale error.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);

    // Entry 0 is the head clear_fault() pops; the rest surface one at a time.
    const std::vector<std::string> queued = {
        "SET_AFC_TOOLCHANGES is deprecated",
        "lane1 Current lane not loaded, LOAD TRIGGER NOT TRIGGERED\n"
        "||==>--||----||-----||\nTRG   LOAD   HUB   TOOL",
        "'lane1' failed to reset to hub, load switch became false during reset",
        "'lane2' failed to reset to hub, load switch became false during reset",
        "lane3 filament failed to trigger pre extruder gear toolhead sensor",
    };

    helper.clear_fault(0);
    REQUIRE(helper.gcode_count("AFC_CLEAR_MESSAGE") == 1); // popped queued[0]

    // Each pop exposes the next head. Four deltas, four more clears.
    for (size_t i = 1; i < queued.size(); ++i) {
        helper.test_parse_afc_state(
            nlohmann::json{{"message", {{"message", queued[i]}, {"type", "error"}}}});
        helper.test_maybe_drain_message_queue();
    }
    REQUIRE(helper.gcode_count("AFC_CLEAR_MESSAGE") == static_cast<int>(queued.size()));

    // Queue empty: stop, and stay stopped.
    helper.test_parse_afc_state(nlohmann::json{{"message", {{"message", ""}, {"type", ""}}}});
    helper.test_maybe_drain_message_queue();
    REQUIRE(helper.gcode_count("AFC_CLEAR_MESSAGE") == static_cast<int>(queued.size()));
}

// Only clear_fault() arms the message drain, and only for a bounded count and
// time. message is a delta field: with an empty queue no later frame disarms it,
// so the deadline keeps it from eating an unrelated error.
TEST_CASE("AFC message drain is armed, counted and expires", "[ams][afc][recovery]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    auto message = [&helper](const char* text) {
        helper.test_parse_afc_state(
            nlohmann::json{{"message", {{"message", text}, {"type", "error"}}}});
        helper.test_maybe_drain_message_queue();
    };

    message("Lane 1 loaded");
    REQUIRE(helper.gcode_count("AFC_CLEAR_MESSAGE") == 0);

    helper.clear_fault(0);
    helper.set_message_drain_deadline_offset(std::chrono::seconds(-1));
    message("filament jam detected");
    REQUIRE(helper.gcode_count("AFC_CLEAR_MESSAGE") == 1);

    helper.clear_captured_gcodes();
    helper.clear_fault(0);
    for (int i = 0; i < 50; ++i) {
        message("still failing");
    }
    CHECK(helper.gcode_count("AFC_CLEAR_MESSAGE") ==
          AmsBackendAfcTestHelper::kMessageDrainMaxClears);
}

TEST_CASE("AFC clear_fault discards queued lane ejects", "[ams][afc][recovery]") {
    // cancel() flushes pending_eject_lanes_ before its IDLE check. clear_fault()
    // replaced cancel() at the error-modal dismiss site, so it must flush too —
    // otherwise dismissing an error leaves a LANE_UNLOAD chain queued to run.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);

    helper.test_queue_pending_eject("lane2");
    helper.test_queue_pending_eject("lane3");
    REQUIRE(helper.test_pending_eject_count() == 2);

    helper.clear_fault(0);

    REQUIRE(helper.test_pending_eject_count() == 0);
}

TEST_CASE("AFC tip method takes a hub's cut from its own status", "[ams][afc][hub][tip_method]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_discovered_lanes({"lane1", "lane2", "lane3", "lane4"}, {"Turtle_1"});
    // AFC.cfg not loaded: nothing known yet.
    AfcTestAccess::update_tip_method_from_config(helper);
    REQUIRE(helper.get_system_info().tip_method == TipMethod::NONE);

    SECTION("the hub reports a cutter: a cut, whatever AFC.cfg carries") {
        helper.feed_afc_hub("Turtle_1", {{"state", false}, {"cut", true}});
        CHECK(helper.get_system_info().tip_method == TipMethod::CUT);
    }
    SECTION("the hub reports none (the V0's 'cut': False): AFC.cfg decides") {
        helper.feed_afc_hub("Turtle_1", {{"state", false}, {"cut", false}});
        CHECK(helper.get_system_info().tip_method == TipMethod::NONE);
        AfcTestAccess::afc_config(helper) = std::make_unique<AfcConfigManager>(nullptr);
        AfcTestAccess::afc_config(helper)->load_from_string("[AFC]\nform_tip: True\n",
                                                            "AFC/AFC.cfg");
        AfcTestAccess::update_tip_method_from_config(helper);
        CHECK(helper.get_system_info().tip_method == TipMethod::TIP_FORM);
    }
    SECTION("the hubs are rediscovered: a hub no longer listed keeps no cutter") {
        helper.feed_afc_hub("Turtle_1", {{"state", false}, {"cut", true}});
        REQUIRE(helper.get_system_info().tip_method == TipMethod::CUT);
        helper.feed_afc_state({{"hubs", {"Turtle_2"}}});
        CHECK(helper.get_system_info().tip_method == TipMethod::NONE);
    }
}

// AFC narrates nothing for a hub cut, so it has no step.
TEST_CASE("AFC unload steps follow the cuts and tip forming AFC runs",
          "[ams][afc][phase_template][tip_method]") {
    using Ids = std::vector<std::string>;
    struct Row {
        const char* name;
        const char* cfg; // nullptr = AFC.cfg not loaded, the hub reports its cut
        Ids unload;
        Ids swap;              // empty = not checked
        const char* narration; // phase of "Unloading lane1", "" = not checked
    };
    const Row rows[] = {
        {"tool_cut and form_tip",
         "[AFC]\ntool_cut: True\nform_tip: True\n",
         {"heat", "cut", "form_tip", "unload"},
         {"heat", "cut", "form_tip", "unload", "feed", "load"},
         "cut"},
        {"hub cut in AFC.cfg",
         "[AFC]\n[AFC_hub Turtle_1]\ncut: True\n",
         {"heat", "unload"},
         {"heat", "unload", "feed", "load"},
         "unload"},
        {"hub cut from the hub's status", nullptr, {"heat", "unload"}, {}, ""},
        {"every cutter and tip forming",
         "[AFC]\ntool_cut: True\nform_tip: True\n[AFC_hub Turtle_1]\ncut: True\n",
         {"heat", "cut", "form_tip", "unload"},
         {},
         ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsBackendAfcTestHelper helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_discovered_lanes({"lane1", "lane2", "lane3", "lane4"}, {"Turtle_1"});
        if (row.cfg) {
            AfcTestAccess::load_afc_cfg(helper, row.cfg);
        } else {
            helper.feed_afc_hub("Turtle_1", {{"state", false}, {"cut", true}});
        }
        const auto ids = [&helper](StepOperationType op) {
            Ids out;
            for (const auto& p : helper.toolchange_phase_template(op))
                out.push_back(p.id);
            return out;
        };
        CHECK(ids(StepOperationType::UNLOAD) == row.unload);
        if (!row.swap.empty()) {
            CHECK(ids(StepOperationType::LOAD_SWAP) == row.swap);
        }
        if (row.narration[0]) {
            CHECK(helper.match_bare_narration_phase("Unloading lane1") ==
                  std::optional<std::string>(row.narration));
        }
    }
}

// Unloaded, AFC.cfg hides nothing; loaded, an absent key is AFC's default, off.
TEST_CASE("AFC load steps follow the poop, wipe and kick settings",
          "[ams][afc][phase_template][service_steps]") {
    using Ids = std::vector<std::string>;
    struct Row {
        const char* cfg; // nullptr = not loaded
        Ids swap;
        Ids fresh; // empty = not checked
    };
    const Row rows[] = {
        {nullptr,
         {"heat", "unload", "feed", "poop", "brush", "kick", "load"},
         {"heat", "feed", "poop", "brush", "kick", "load"}},
        {"[AFC]\npoop: True\nwipe: False\nkick: False\n",
         {"heat", "unload", "feed", "poop", "load"},
         {"heat", "feed", "poop", "load"}},
        {"[AFC]\npoop: False\nwipe: False\nkick: False\n",
         {"heat", "unload", "feed", "load"},
         {"heat", "feed", "load"}},
        {"[AFC]\npoop: True\nwipe: True\nkick: True\n",
         {"heat", "unload", "feed", "poop", "brush", "kick", "load"},
         {}},
        {"[AFC]\ntool_cut: False\n", {"heat", "unload", "feed", "load"}, {}},
        // The tip step and the service steps filter independently.
        {"[AFC]\nform_tip: True\npoop: False\nwipe: True\nkick: False\n",
         {"heat", "form_tip", "unload", "feed", "brush", "load"},
         {}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.cfg ? row.cfg : "not loaded");
        AmsBackendAfcTestHelper helper;
        helper.initialize_test_lanes_with_slots(4);
        if (row.cfg) {
            AfcTestAccess::load_afc_cfg(helper, row.cfg);
        }
        const auto ids = [&helper](StepOperationType op) {
            Ids out;
            for (const auto& p : helper.toolchange_phase_template(op))
                out.push_back(p.id);
            return out;
        };
        CHECK(ids(StepOperationType::LOAD_SWAP) == row.swap);
        if (!row.fresh.empty()) {
            CHECK(ids(StepOperationType::LOAD_FRESH) == row.fresh);
        }
    }
}
