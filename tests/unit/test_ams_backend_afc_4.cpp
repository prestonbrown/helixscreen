// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_afc.h"
#include "ams_backend_afc_split_common.h"

// LANE_UNLOAD serialization
//
// Rapid-fire LANE_UNLOAD commands overlap their lane LED animations and stepper
// work on AFC's MCU, which contributes to Klippy "Timer too close" shutdowns.
// eject_lane() queues consecutive requests and dispatches them one at a time,
// firing the next only when the previous completes.

TEST_CASE_METHOD(AfcFourRunningLanes, "AFC eject_lane drains queue in order on each completion",
                 "[ams][afc][eject][serialization]") {
    helper.defer_lane_unload_complete = true;

    REQUIRE(helper.eject_lane(0).success());
    REQUIRE(helper.eject_lane(1).success());
    REQUIRE(helper.eject_lane(2).success());
    REQUIRE(helper.eject_lane(3).success());

    // After each completion, the next queued eject should fire.
    helper.complete_pending_unload();
    REQUIRE(helper.captured_gcodes.size() == 2);
    REQUIRE(helper.captured_gcodes[1] == "LANE_UNLOAD LANE=lane2");

    helper.complete_pending_unload();
    REQUIRE(helper.captured_gcodes.size() == 3);
    REQUIRE(helper.captured_gcodes[2] == "LANE_UNLOAD LANE=lane3");

    helper.complete_pending_unload();
    REQUIRE(helper.captured_gcodes.size() == 4);
    REQUIRE(helper.captured_gcodes[3] == "LANE_UNLOAD LANE=lane4");

    // Queue empty — further completions do nothing.
    helper.complete_pending_unload();
    REQUIRE(helper.captured_gcodes.size() == 4);
}

TEST_CASE_METHOD(AfcFourRunningLanes,
                 "AFC eject_lane deduplicates consecutive duplicate slot requests",
                 "[ams][afc][eject][serialization]") {
    helper.defer_lane_unload_complete = true;

    REQUIRE(helper.eject_lane(0).success());
    // Repeat-tap the same lane while the first is still running.
    REQUIRE(helper.eject_lane(1).success());
    REQUIRE(helper.eject_lane(1).success()); // dup — should be coalesced
    REQUIRE(helper.eject_lane(1).success()); // dup — should be coalesced

    helper.complete_pending_unload();
    helper.complete_pending_unload();

    // Expected dispatches: lane1, lane2 (only one lane2, despite three taps).
    REQUIRE(helper.captured_gcodes.size() == 2);
    REQUIRE(helper.captured_gcodes[0] == "LANE_UNLOAD LANE=lane1");
    REQUIRE(helper.captured_gcodes[1] == "LANE_UNLOAD LANE=lane2");
}

TEST_CASE_METHOD(AfcFourRunningLanes, "AFC cancel drops queued ejects but lets in-flight complete",
                 "[ams][afc][eject][serialization][cancel]") {
    helper.defer_lane_unload_complete = true;

    REQUIRE(helper.eject_lane(0).success());
    REQUIRE(helper.eject_lane(1).success());
    REQUIRE(helper.eject_lane(2).success());
    REQUIRE(helper.eject_lane(3).success());
    REQUIRE(helper.captured_gcodes.size() == 1); // only lane1 dispatched

    // Cancel should drop queued lane2/lane3/lane4 but not abort the in-flight
    // lane1 — its completion callback is still pending.
    helper.cancel();

    // The in-flight callback firing now should NOT dispatch a queued next
    // (queue was cleared). It should just clear eject_in_flight_.
    helper.complete_pending_unload();
    REQUIRE(helper.captured_gcodes.size() == 1); // no new dispatches

    // A fresh eject after cancel completes should fire immediately.
    REQUIRE(helper.eject_lane(2).success());
    REQUIRE(helper.captured_gcodes.size() == 2);
    REQUIRE(helper.captured_gcodes[1] == "LANE_UNLOAD LANE=lane3");
}

// Slot status mapping: AFC "Loaded" vs tool_loaded

TEST_CASE("AFC lane status: only filament at the toolhead is LOADED", "[ams][afc][status]") {
    struct Row {
        const char* what;
        bool tool_loaded;
        const char* status;
        SlotStatus expected;
    };
    // Hub-loaded filament is ready to load to the toolhead, so AVAILABLE; OpenAMS
    // uses the "Tooled" status string as its own toolhead-loaded indicator.
    const Row row =
        GENERATE(Row{"hub-loaded", false, "Loaded", SlotStatus::AVAILABLE},
                 Row{"tool_loaded", true, "Loaded", SlotStatus::LOADED},
                 Row{"Tooled without tool_loaded", false, "Tooled", SlotStatus::LOADED});
    CAPTURE(row.what);
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes(4);
    helper.initialize_slots_from_discovery();
    helper.feed_afc_stepper("lane1", {{"prep", true},
                                      {"load", true},
                                      {"loaded_to_hub", true},
                                      {"tool_loaded", row.tool_loaded},
                                      {"material", "ASA"},
                                      {"color", "#000000"},
                                      {"map", "T0"},
                                      {"status", row.status},
                                      {"weight", 570}});

    auto info = helper.get_system_info();
    auto* slot = info.get_slot_global(0);
    REQUIRE(slot != nullptr);
    REQUIRE(slot->status == row.expected);
    if (row.expected == SlotStatus::AVAILABLE) {
        // Not the "current" loaded slot either.
        REQUIRE(info.current_slot == -1);
        REQUIRE_FALSE(info.filament_loaded);
    }
}

TEST_CASE_METHOD(AfcFourLanes, "AFC filament_loaded follows the stepper's tool_loaded",
                 "[ams][afc][status]") {
    // No top-level "filament_loaded": lane stepper data alone drives the loaded state.
    auto lane4 = [&](bool at_toolhead) {
        helper.feed_afc_stepper("lane4", {{"tool_loaded", at_toolhead},
                                          {"status", at_toolhead ? "Tooled" : "Loaded"},
                                          {"prep", true},
                                          {"load", true},
                                          {"loaded_to_hub", true},
                                          {"map", "T3"},
                                          {"material", "ABS"}});
        return helper.get_system_info();
    };

    auto info = lane4(true);
    REQUIRE(info.filament_loaded);
    REQUIRE(info.current_slot == 3);
    REQUIRE(info.get_slot_global(3)->status == SlotStatus::LOADED);

    info = lane4(false);
    REQUIRE_FALSE(info.filament_loaded);
    REQUIRE(info.get_slot_global(3)->status == SlotStatus::AVAILABLE);
}

// filament_loaded derived from stepper tool_loaded (no top-level AFC field)

TEST_CASE("AFC current_tool cleared on unload (current_load null)",
          "[ams][afc][status][current_tool]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    // First: load lane2
    helper.feed_afc_state({{"current_load", "lane2"},
                           {"current_state", "Idle"},
                           {"lanes", {"lane1", "lane2", "lane3", "lane4"}}});

    auto info = helper.get_system_info();
    REQUIRE(info.current_tool == 1); // lane2 → slot 1 → T1
    REQUIRE(info.filament_loaded);

    // Then: unload — current_load becomes null
    helper.feed_afc_state({{"current_load", nullptr},
                           {"current_state", "Idle"},
                           {"lanes", {"lane1", "lane2", "lane3", "lane4"}}});

    info = helper.get_system_info();
    REQUIRE(info.current_tool == -1); // cleared
    REQUIRE(info.current_slot == -1);
    REQUIRE_FALSE(info.filament_loaded);
}

// manages_active_spool() Tests
//
// AFC manages Spoolman's active spool natively (calls spoolman_set_active_spool
// on tool load/unload). HelixScreen must NOT call set_active_spool when AFC is
// the active backend, to avoid racing with AFC's own calls.

TEST_CASE("AFC reports the manages_active_spool the shared case table claims",
          "[ams][afc][spoolman][plugin_filament]") {
    const auto rows = helix::test::ownership_rows_for("AFC");
    REQUIRE_FALSE(rows.empty());
    AmsBackendAfcTestHelper helper;
    for (const auto& row : rows) {
        INFO(row["name"].get<std::string>());
        CHECK(helper.manages_active_spool() == row["manages_active_spool"].get<bool>());
    }
}

// auto_unloads_after_print() driven by per-printer SettingsManager toggle
//
// Unlike CFS/IFS (which hardcode auto_unloads_after_print()==true), AFC's
// post-print unload depends on the user's macros. The behaviour is controlled
// by a per-printer setting: get_unload_after_print() (default false). The
// pre-print runout warning is suppressed only when the setting is enabled.

TEST_CASE_METHOD(LVGLTestFixture, "AFC Unload at end is a device action over the setting",
                 "[ams][afc][capability][device_actions]") {
    helix::Config* config = helix::Config::get_instance();
    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();
    settings.set_unload_after_print(false);
    const std::string path = config->df() + "ams/unload_after_print";

    AmsBackendAfcTestHelper helper;
    auto find = [&]() -> std::optional<helix::printer::DeviceAction> {
        for (auto& a : helper.get_device_actions()) {
            if (a.id == "unload_at_end") {
                return a;
            }
        }
        return std::nullopt;
    };

    auto action = find();
    REQUIRE(action.has_value());
    CHECK(action->type == helix::printer::ActionType::TOGGLE);
    CHECK(std::any_cast<bool>(action->current_value) == false);
    CHECK_FALSE(helper.auto_unloads_after_print());

    REQUIRE(helper.execute_device_action("unload_at_end", std::any(true)).success());
    CHECK(settings.get_unload_after_print());
    CHECK(config->get<bool>(path, false));
    CHECK(helper.auto_unloads_after_print());
    CHECK(std::any_cast<bool>(find()->current_value) == true);

    CHECK_FALSE(helper.execute_device_action("unload_at_end", std::any(1)).success());
    CHECK(settings.get_unload_after_print());

    REQUIRE(helper.execute_device_action("unload_at_end", std::any(false)).success());
    CHECK_FALSE(config->get<bool>(path, true));
    CHECK_FALSE(helper.auto_unloads_after_print());
}

TEST_CASE("AFC toolchanger load and tool change follow AFC's map, not extruder order",
          "[ams][afc][toolchanger][1824]") {
    AmsBackendAfcTestHelper helper;
    setup_interleaved_toolchanger(helper);
    REQUIRE(helper.get_slot_count() == 7);
    REQUIRE(helper.get_slot_name(0) == "lane1");
    REQUIRE(helper.get_slot_name(5) == "e1");

    SECTION("load lane1 (T0, on e3) names the lane") {
        REQUIRE(helper.load_filament(0));
        REQUIRE(helper.captured_gcodes == std::vector<std::string>{"CHANGE_TOOL LANE=lane1"});
    }

    SECTION("load e1 (T3, on e1) names the lane") {
        REQUIRE(helper.load_filament(5));
        REQUIRE(helper.captured_gcodes == std::vector<std::string>{"CHANGE_TOOL LANE=e1"});
    }

    // A tool change on a toolchanger mounts the head the T number's lane feeds
    // and moves no filament; T{n} would run CHANGE_TOOL and swap lanes.
    SECTION("change_tool(0) mounts e3, the head lane1 (T0) feeds") {
        REQUIRE(helper.change_tool(0));
        REQUIRE(helper.captured_gcodes == std::vector<std::string>{"AFC_SELECT_TOOL TOOL=e3"});
    }

    SECTION("change_tool(3) mounts e1") {
        REQUIRE(helper.change_tool(3));
        REQUIRE(helper.captured_gcodes == std::vector<std::string>{"AFC_SELECT_TOOL TOOL=e1"});
    }

    SECTION("change_tool(5) mounts e2, past the end of the extruder list") {
        REQUIRE(helper.change_tool(5));
        REQUIRE(helper.captured_gcodes == std::vector<std::string>{"AFC_SELECT_TOOL TOOL=e2"});
    }
}

TEST_CASE("AFC toolchanger: a T number with no lane refuses instead of guessing a head",
          "[ams][afc][toolchanger][1824]") {
    AmsBackendAfcTestHelper helper;
    setup_interleaved_toolchanger(helper);
    // Move lane4 off T6, so no lane carries T6.
    helper.feed_afc_stepper("lane4", {{"map", "T0"}, {"extruder", "e3"}});
    CHECK_FALSE(helper.change_tool(6));
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("AFC toolchanger: a head with no toolchanger_unit warns and still sends",
          "[ams][afc][toolchanger][1850]") {
    // AFC gives a head a tool lane only when its AFC_extruder sets
    // toolchanger_unit. AFC_SELECT_TOOL on any other head logs an error and
    // returns ok without moving, so the screen waits on Selecting. That is
    // warned, not refused: configfile is the only evidence.
    struct Row {
        const char* name;
        int tool;
        bool lane_after_configfile;
        const char* gcode;
        bool warns;
    };
    const Row row = GENERATE(
        Row{"T5 feeds e2, off the toolchanger", 5, false, "AFC_SELECT_TOOL TOOL=e2", true},
        Row{"lane parsed before configfile answered", 3, false, "AFC_SELECT_TOOL TOOL=e1", false},
        Row{"lane parsed after it", 3, true, "AFC_SELECT_TOOL TOOL=extruder1", false});
    INFO(row.name);

    AmsBackendAfcTestHelper helper;
    setup_interleaved_toolchanger(helper);
    auto section = [](const char* klipper_name, bool on_toolchanger) {
        nlohmann::json s = {{"extruder_name", klipper_name}};
        if (on_toolchanger) {
            s["toolchanger_unit"] = "AFC_Toolchanger Tools";
        }
        return s;
    };
    const nlohmann::json settings = {{"afc_extruder e0", section("extruder", true)},
                                     {"afc_extruder e1", section("extruder1", true)},
                                     {"afc_extruder e2", section("extruder2", false)},
                                     {"afc_extruder e3", section("extruder3", true)}};
    AfcTestAccess::apply_configfile_topology(
        helper, AmsBackendAfc::parse_configfile_topology(
                    {{"result", {{"status", {{"configfile", {{"settings", settings}}}}}}}}));
    if (row.lane_after_configfile) {
        helper.feed_afc_stepper("e1", {{"map", "T3"}, {"extruder", "e1"}});
    }

    LogCapture log;
    REQUIRE(helper.change_tool(row.tool));
    CHECK(helper.captured_gcodes == std::vector<std::string>{row.gcode});
    CHECK(log.has_line_with({"sets no toolchanger_unit"}) == row.warns);
}

TEST_CASE("AFC change_tool takes a T number above the lane count when a lane carries it",
          "[ams][afc][toolchanger][tool_mapping]") {
    // T numbers belong to lanes, not to lane positions: lane4 mapped to T7 on
    // a four-lane unit is a legal map, and T7 is the tool that runs it.
    SECTION("single extruder sends T7") {
        AmsBackendAfcTestHelper helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_running(true);
        helper.feed_afc_stepper("lane4", {{"map", "T7"}});
        helper.captured_gcodes.clear();
        REQUIRE(helper.change_tool(7));
        CHECK(helper.captured_gcodes == std::vector<std::string>{"T7"});
    }

    SECTION("a toolchanger mounts the head T9's lane feeds") {
        AmsBackendAfcTestHelper helper;
        setup_interleaved_toolchanger(helper);
        helper.feed_afc_stepper("lane4", {{"map", "T9"}, {"extruder", "e3"}});
        helper.captured_gcodes.clear();
        REQUIRE(helper.change_tool(9));
        CHECK(helper.captured_gcodes == std::vector<std::string>{"AFC_SELECT_TOOL TOOL=e3"});
    }

    SECTION("a T number AFC has not registered is still refused") {
        AmsBackendAfcTestHelper helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_running(true);
        helper.feed_afc_state({{"maps", {"T0", "T1", "T2", "T3"}}});
        helper.captured_gcodes.clear();
        CHECK_FALSE(helper.change_tool(5));
        CHECK(helper.captured_gcodes.empty());
    }

    SECTION("before AFC publishes its maps, a T number past the lanes that no lane carries is "
            "refused") {
        AmsBackendAfcTestHelper helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_running(true);
        helper.captured_gcodes.clear();
        CHECK(helper.change_tool(999).result == AmsResult::INVALID_TOOL);
        CHECK(helper.change_tool(4).result == AmsResult::INVALID_TOOL);
        CHECK(helper.captured_gcodes.empty());
        REQUIRE(helper.change_tool(3));
        CHECK(helper.captured_gcodes == std::vector<std::string>{"T3"});
    }
}

TEST_CASE("AFC SET_MAP takes a T number above the lane count when a lane carries it",
          "[ams][afc][tool_mapping][remap]") {
    // AFC's SET_MAP accepts MAP=T<n> when some lane's map registers T<n>, and
    // refuses any other. lane4 runs T7 on a four-lane unit, so moving T7 onto
    // lane2 (a user remap, or the restore of one) is a legal command.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.feed_afc_stepper("lane4", {{"map", "T7"}});
    helper.captured_gcodes.clear();

    CHECK(helper.can_set_tool_mapping(7, 1).success());
    REQUIRE(helper.set_tool_mapping(7, 1).success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{"SET_MAP LANE=lane2 MAP=T7"});

    SECTION("a T number AFC has not registered is refused, as AFC refuses it") {
        helper.feed_afc_state({{"maps", {"T0", "T1", "T2", "T3", "T7"}}});
        helper.captured_gcodes.clear();
        CHECK_FALSE(helper.can_set_tool_mapping(5, 1).success());
        CHECK_FALSE(helper.set_tool_mapping(5, 1).success());
        CHECK(helper.captured_gcodes.empty());
    }
}

TEST_CASE("AFC lane settings show the tool a multi-tool lane is running",
          "[ams][afc][tool_mapping][lane_settings]") {
    // lane1 carries T1 and T5 and is running T5. Both route to it, so the first
    // match in the tool table is T1, which is not what the lane is doing.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.feed_afc_stepper("lane1", {{"map", {"T1", "T5"}}, {"current_map", "T5"}});
    helper.feed_afc_stepper("lane2", {{"map", {"T0"}}});
    REQUIRE(helper.get_tool_mapping()[1] == 0);
    REQUIRE(helper.get_tool_mapping()[5] == 0);

    CHECK(helix::ui::lane_settings::assigned_tool(helper, 0) == 5);
    CHECK(helix::ui::lane_settings::assigned_tool(helper, 1) == 0);
}

TEST_CASE("AFC: a two-step swap applies both halves", "[ams][afc][tool_mapping][remap]") {
    // A remap or restore loop exchanging two lanes sends SET_MAP for one tool
    // and then the other. AFC's SET_MAP swaps the two lanes' maps, so after the
    // first command the displaced tool sits on the other lane and is still a
    // registered T number: the second half must not be refused.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.feed_afc_stepper("lane1", {{"map", "T0"}});
    helper.feed_afc_stepper("lane2", {{"map", "T1"}});
    helper.feed_afc_stepper("lane3", {{"map", "T2"}});
    helper.feed_afc_stepper("lane4", {{"map", "T3"}});
    helper.feed_afc_state({{"maps", {"T0", "T1", "T2", "T3"}}});
    helper.captured_gcodes.clear();

    REQUIRE(helper.set_tool_mapping(0, 1).success());
    CHECK(helper.get_tool_mapping() == std::vector<int>{1, 0, 2, 3});
    REQUIRE(helper.set_tool_mapping(1, 0).success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"SET_MAP LANE=lane2 MAP=T0", "SET_MAP LANE=lane1 MAP=T1"});
}

TEST_CASE("AFC: an extra tool on a multi-tool lane routes to that lane",
          "[ams][afc][tool_mapping][routing]") {
    // AFC virtual tools: lane1 carries T0 and T4. T4 is a registered command
    // that runs lane1, so it is a tool change, a legal SET_MAP target, and a
    // tool the printer routes to lane1, not one with no lane assigned.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    helper.feed_afc_stepper("lane1", {{"map", {"T0", "T4"}}, {"current_map", "T0"}});
    helper.feed_afc_stepper("lane2", {{"map", {"T1"}}});
    helper.feed_afc_stepper("lane3", {{"map", {"T2"}}});
    helper.feed_afc_stepper("lane4", {{"map", {"T3"}}});
    helper.feed_afc_state({{"maps", {"T0", "T1", "T2", "T3", "T4"}}});
    helper.captured_gcodes.clear();

    CHECK(helper.firmware_default_routing().head(4) == 0);
    CHECK(helper.firmware_default_routing().head(0) == 0);
    CHECK(helper.can_set_tool_mapping(4, 2).success());
    REQUIRE(helper.change_tool(4));
    CHECK(helper.captured_gcodes == std::vector<std::string>{"T4"});
}

TEST_CASE("AFC toolchanger: Load on a seated machine plans load_filament, not change_tool",
          "[ams][afc][toolchanger][dispatch][1824]") {
    // change_tool() on a toolchanger only mounts a head. A swap Load must reach
    // load_filament() (`CHANGE_TOOL LANE=`), which unloads the seated lane itself.
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    helper.setup_toolchanger(2);
    helper.set_filament_loaded(true);
    helper.set_current_slot(0);

    // Read the caps the way the Load button does, so the trait has to cross
    // read_backend_caps() to reach the planner.
    AmsSystemInfo info;
    const helix::ui::BackendCaps caps = helix::ui::read_backend_caps(&helper, info, 1);
    REQUIRE(caps.needs_unload_before_load); // the swap arm would otherwise fire
    REQUIRE(caps.load_swaps_seated_lane);

    auto plan = helix::ui::plan_load(info, caps, /*target_slot=*/1, /*macro_available=*/false,
                                     /*macro_user_configured=*/false);
    CHECK(plan.ams_call == helix::ui::AmsCall::Load);
    CHECK(plan.ams_arg == 1);
}

// AFC's CHANGE_TOOL logs "Filament loaded in bypass, not doing tool load" and
// returns without a G-code error, and a virtual bypass stays on after its spool
// is pulled out, so the refusal has to come from here, at planning, before any
// preheat or homing.
TEST_CASE_METHOD(AfcBypassOn, "AFC refuses a lane load while bypass mode is on",
                 "[ams][afc][bypass][dispatch][bypass-load-refusal]") {
    SECTION("virtual switch, toolhead empty: turn bypass off") {
        stage(/*hardware_switch=*/false, Head::Empty);
        const auto plan = plan_lane_tap(1);
        CHECK(plan.refusal == helix::ui::FilamentRefusal::BackendRefused);
        CHECK(plan.backend_refusal.result == AmsResult::WRONG_STATE);
        CHECK(plan.backend_refusal.suggestion != remove_spool_advice());
        CHECK(helper.load_filament(1).result == AmsResult::WRONG_STATE);
        CHECK(helper.change_tool(1).result == AmsResult::WRONG_STATE); // T<n> runs CHANGE_TOOL
        CHECK(helper.captured_gcodes.empty());
        REQUIRE(helper.disable_bypass());
        CHECK(helper.has_gcode("SET_FILAMENT_SENSOR SENSOR=virtual_bypass ENABLE=0"));
    }
    // An engaged bypass reads as loaded with no sensor to say otherwise, which
    // would otherwise plan BypassLoaded after the spool is already out.
    SECTION("virtual switch, no toolhead sensor: turn bypass off, not remove the spool") {
        stage(/*hardware_switch=*/false, Head::NoSensor);
        REQUIRE(helper.get_system_info().filament_loaded);
        const auto plan = plan_lane_tap(1);
        CHECK(plan.refusal == helix::ui::FilamentRefusal::BackendRefused);
        CHECK(plan.backend_refusal.suggestion != remove_spool_advice());
    }
    // The screen refuses to drive a hardware switch, so "turn bypass off" is
    // advice the user cannot follow.
    SECTION("hardware switch, toolhead empty: remove the spool") {
        stage(/*hardware_switch=*/true, Head::Empty);
        const auto plan = plan_lane_tap(1);
        CHECK(plan.refusal == helix::ui::FilamentRefusal::BackendRefused);
        CHECK(plan.backend_refusal.suggestion == remove_spool_advice());
    }
    // The toolhead reading is machine-wide and a parked head holds its own
    // filament, so a toolchanger cannot confirm a bypass strand.
    SECTION("toolchanger with a parked head loaded: turn bypass off") {
        helper.set_supports_bypass(true);
        helper.set_discovered_sensors({"filament_switch_sensor virtual_bypass"});
        AfcTestAccess::apply_configfile_topology(
            helper,
            AmsBackendAfc::parse_configfile_topology(
                {{"result",
                  {{"status",
                    {{"configfile",
                      {{"settings",
                        {{"afc_extruder extruder", {{"pin_tool_start", "sht36:PA1"}}},
                         {"afc_extruder extruder1", {{"pin_tool_start", "sht36b:PA1"}}}}}}}}}}}}));
        helper.feed_afc_state({{"extruders", {"extruder", "extruder1"}}});
        helper.feed_afc_extruder("extruder", {{"tool_start_status", false}});
        helper.feed_afc_extruder("extruder1", {{"tool_start_status", true}});
        helper.feed_afc_state({{"bypass_state", true}});
        helper.captured_gcodes.clear();

        const auto plan = plan_lane_tap(1);
        CHECK(plan.refusal == helix::ui::FilamentRefusal::BackendRefused);
        CHECK(plan.backend_refusal.suggestion != remove_spool_advice());
        REQUIRE(helper.disable_bypass());
        CHECK(helper.has_gcode("SET_FILAMENT_SENSOR SENSOR=virtual_bypass ENABLE=0"));
    }
    // Turning bypass off would let the next tap feed a lane into the strand.
    SECTION("strand confirmed at the toolhead: the planner's remove-the-spool refusal") {
        const bool hardware_switch = GENERATE(false, true);
        stage(hardware_switch, Head::Full);
        CHECK(plan_lane_tap(1).refusal == helix::ui::FilamentRefusal::BypassLoaded);
        const AmsError load = helper.load_filament(1);
        CHECK(load.result == AmsResult::WRONG_STATE);
        CHECK(load.suggestion == remove_spool_advice());
        CHECK(helper.disable_bypass().result == AmsResult::WRONG_STATE);
        CHECK(helper.captured_gcodes.empty());
    }
}

TEST_CASE_METHOD(AfcFourRunningLanes, "AFC loads a lane once bypass mode is off",
                 "[ams][afc][bypass][bypass-load-refusal]") {
    helper.set_supports_bypass(true);
    helper.feed_afc_state({{"bypass_state", true}});
    helper.feed_afc_state({{"bypass_state", false}});
    helper.captured_gcodes.clear();

    REQUIRE(helper.load_filament(1));
    CHECK(helper.captured_gcodes == std::vector<std::string>{"CHANGE_TOOL LANE=lane2"});
}

// TOOL_UNLOAD LANE=<lane> picks up the lane's tool first, so a requested lane is
// unloaded even in toolchanger mode (#999). Under bypass no lane feeds the head:
// naming one would unload an empty bay while the external spool stayed threaded.
TEST_CASE("AFC unload_filament names a lane only when one is asked for",
          "[ams][afc][toolchanger][bypass]") {
    struct Row {
        const char* name;
        int tools; // 0 = single extruder
        bool bypass;
        std::optional<int> slot; // nullopt = unload whatever is loaded
        const char* gcode;
    };
    const Row row = GENERATE(Row{"toolchanger, no slot", 2, false, std::nullopt, "TOOL_UNLOAD"},
                             Row{"toolchanger, slot 0", 4, false, 0, "TOOL_UNLOAD LANE=lane1"},
                             Row{"toolchanger, slot 3", 4, false, 3, "TOOL_UNLOAD LANE=lane4"},
                             Row{"bypass sentinel", 0, true, -2, "TOOL_UNLOAD"},
                             Row{"single extruder, no slot", 0, false, std::nullopt, "TOOL_UNLOAD"},
                             Row{"single extruder, slot 3", 0, false, 3, "TOOL_UNLOAD LANE=lane4"});
    INFO(row.name);

    AfcFourRunningLanes rig;
    auto& helper = rig.helper;
    helper.set_filament_loaded(true);
    if (row.tools > 0) {
        helper.setup_toolchanger(row.tools);
    }
    if (row.bypass) {
        helper.set_supports_bypass(true);
        helper.set_current_slot(-2);
    }

    const auto result =
        row.slot ? helper.unload_filament(*row.slot) : helper.unload_active_filament();

    REQUIRE(result);
    CHECK(helper.captured_gcodes == std::vector<std::string>{row.gcode});
}

// The filament panel's Unload reads current_slot and filament_loaded for the
// bypass target, and Moonraker sends deltas, so each can arrive alone.
TEST_CASE_METHOD(AfcFourRunningLanes,
                 "AFC bypass holds across a lane frame and releases on a lone delta",
                 "[ams][afc][bypass][bypass-lane-frame]") {
    helper.set_supports_bypass(true);
    helper.feed_afc_state({{"bypass_state", true}});
    REQUIRE(helper.get_system_info().current_slot == -2);

    helper.feed_afc_stepper("lane1", {{"prep", true}, {"load", true}, {"tool_loaded", false}});
    auto sys = helper.get_system_info();
    CHECK(sys.current_slot == -2);
    CHECK(sys.filament_loaded);

    helper.feed_afc_state({{"bypass_state", false}});
    sys = helper.get_system_info();
    CHECK(sys.current_slot == -1);
    CHECK_FALSE(sys.filament_loaded);
}

// bypass_state is a mode switch that stays on after the external spool is
// pulled out; a fitted toolhead sensor reading empty means nothing is loaded.
TEST_CASE_METHOD(AfcFourRunningLanes,
                 "AFC bypass is loaded only as far as the toolhead sensor says",
                 "[ams][afc][bypass][bypass-lane-frame]") {
    helper.set_supports_bypass(true);
    AfcTestAccess::apply_configfile_topology(
        helper,
        AmsBackendAfc::parse_configfile_topology(
            {{"result",
              {{"status",
                {{"configfile",
                  {{"settings",
                    {{"afc_extruder extruder", {{"pin_tool_start", "sht36:PA1"}}}}}}}}}}}}));
    helper.feed_afc_extruder("extruder", {{"tool_start_status", false}});
    helper.feed_afc_state({{"bypass_state", true}});

    CHECK(helper.get_system_info().current_slot == -2);
    CHECK_FALSE(helper.get_system_info().filament_loaded);

    helper.feed_afc_extruder("extruder", {{"tool_start_status", true}});
    CHECK(helper.get_system_info().current_slot == -2);
    CHECK(helper.get_system_info().filament_loaded);

    helper.feed_afc_extruder("extruder", {{"tool_start_status", false}});
    CHECK_FALSE(helper.get_system_info().filament_loaded);
}

// LED device actions (multi-extruder toolchanger mode)

TEST_CASE("AFC per-tool device actions carry the tool as data, not in the label",
          "[ams][afc][toolchanger][led]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.setup_toolchanger(2);

    auto find = [&](const std::string& id) -> std::optional<helix::printer::DeviceAction> {
        for (auto& a : helper.get_device_actions()) {
            if (a.id == id) {
                return a;
            }
        }
        return std::nullopt;
    };

    for (int t = 0; t < 2; ++t) {
        for (const char* id :
             {"tool_stn", "tool_stn_unload", "tool_sensor_after_extruder", "led_extruder"}) {
            const std::string full = std::string(id) + "_T" + std::to_string(t);
            INFO(full);
            const auto a = find(full);
            REQUIRE(a.has_value());
            CHECK(a->tool_index == t);
        }
    }

    // The LED label names the action the tap performs next.
    REQUIRE(helper.execute_device_action("led_extruder_T1").success());
    CHECK(find("led_extruder_T1")->label == "Turn Off Toolhead LED");
    CHECK(find("led_extruder_T0")->label == "Turn On Toolhead LED");
}

// Each head's LED toggles through AFC_SET_EXTRUDER_LED on that head's extruder,
// starting on; a T number past the heads is refused.
TEST_CASE("AFC led_extruder_T<n> toggles that head's LED", "[ams][afc][toolchanger][led]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.setup_toolchanger(2);

    SECTION("T0 on, then off") {
        REQUIRE(helper.execute_device_action("led_extruder_T0"));
        CHECK(helper.has_gcode("AFC_SET_EXTRUDER_LED EXTRUDER=extruder TURN_ON=1"));
        helper.clear_captured_gcodes();
        REQUIRE(helper.execute_device_action("led_extruder_T0"));
        CHECK(helper.has_gcode("AFC_SET_EXTRUDER_LED EXTRUDER=extruder TURN_ON=0"));
    }
    SECTION("T1") {
        REQUIRE(helper.execute_device_action("led_extruder_T1"));
        CHECK(helper.has_gcode("AFC_SET_EXTRUDER_LED EXTRUDER=extruder1 TURN_ON=1"));
    }
    SECTION("a head that does not exist") {
        CHECK_FALSE(helper.execute_device_action("led_extruder_T5"));
        CHECK(helper.captured_gcodes.empty());
    }
}
