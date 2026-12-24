// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_settings.h"
#include "ui_panel_filament.h"
#include "ui_print_select_detail_view.h"
#include "ui_print_start_controller.h"
#include "ui_test_utils.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "../test_helpers/filament_accounting_cases.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "ams_backend_afc.h"
#include "ams_state.h"
#include "ams_step_model.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "filament_op_execute.h"
#include "filament_op_router.h"
#include "filament_slot_override_store.h"
#include "gcode_footer_summary.h"
#include "lane_source_store.h"
#include "lvgl_ui_test_fixture.h"
#include "moonraker_api.h"
#include "moonraker_api_mock.h"
#include "print_start_inputs.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/config_dir_guard.h"
#include "test_helpers/log_capture.h"
#include "test_helpers/mock_printer.h"
#include "test_helpers/print_start_controller_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/update_queue_test_access.h"
#include "tools_used_cache.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
nlohmann::json unit_object(const std::vector<std::string>& lanes,
                           const std::vector<std::string>& extruders,
                           const std::vector<std::string>& hubs) {
    return {{"lanes", lanes},
            {"extruders", extruders},
            {"hubs", hubs},
            {"buffers", nlohmann::json::array()}};
}
} // namespace

// 2b: Unit-level object data

// One HTLF unit with lanes 0 and 1 wired straight to their own extruders and
// lanes 2 and 3 merged through its hub. Loading a direct lane disturbs nothing;
// loading a hub lane must first clear the shared path.
TEST_CASE("AFC MIXED unit routes, publishes and unloads lane by lane",
          "[ams][afc][topology][mixed][dispatch]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_zero_based(4);
    helper.initialize_slots_from_discovery();
    helper.setup_toolchanger(3);
    // Lane frames come before the unit object, as Moonraker sends them.
    const std::array<std::array<const char*, 2>, 4> lanes{{{"extruder", "direct"},
                                                           {"extruder1", "direct"},
                                                           {"extruder2", "HTLF_1"},
                                                           {"extruder2", "HTLF_1"}}};
    for (int i = 0; i < 4; ++i) {
        helper.feed_afc_stepper(
            "lane" + std::to_string(i),
            {{"extruder", lanes[i][0]}, {"hub", lanes[i][1]}, {"status", "Loaded"}});
    }
    helper.feed_afc_state({{"units", {"HTLF HTLF_1"}}});
    helper.feed_status_update(
        {{"AFC_HTLF HTLF_1", unit_object({"lane0", "lane1", "lane2", "lane3"},
                                         {"extruder", "extruder1", "extruder2"}, {"HTLF_1"})}});
    helper.set_filament_loaded(true);
    helper.set_current_slot(2);

    REQUIRE(helper.get_unit_infos().size() == 1);
    CHECK(helper.get_unit_infos()[0].topology == PathTopology::MIXED);
    CHECK(helper.get_unit_infos()[0].lane_is_hub_routed ==
          std::vector<bool>{false, false, true, true});
    CHECK(helper.get_topology() == PathTopology::MIXED);
    AmsSystemInfo info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].topology == PathTopology::MIXED);
    CHECK(info.units[0].lane_is_hub_routed == std::vector<bool>{false, false, true, true});
    const int first = info.units[0].first_slot_global_index;
    CHECK_FALSE(helper.needs_unload_before_load(info, first + 1));
    CHECK(helper.needs_unload_before_load(info, first + 3));

    // Lane 2 moves to a direct route. Lane 3 keeps the unit MIXED, and the
    // published routing still follows.
    helper.feed_afc_stepper("lane2", {{"hub", "direct"}});
    info = helper.get_system_info();
    CHECK(info.units[0].topology == PathTopology::MIXED);
    CHECK(info.units[0].lane_is_hub_routed == std::vector<bool>{false, false, false, true});
}

// The path canvas draws one nozzle behind a hub or one per toolhead from this
// answer. A hub box with an extruder per lane (an ACE feeding four heads) is
// still PARALLEL; four hubs into one extruder is HUB.
TEST_CASE("AFC classifies a unit's shape from its lanes, hubs and extruders",
          "[ams][afc][topology][toolchanger]") {
    using Names = std::vector<std::string>;
    const Names one{"extruder4"};
    const Names three{"extruder", "extruder1", "extruder2"};
    const Names four{"extruder", "extruder1", "extruder2", "extruder3"};
    const Names mine{"extruder", "extruder1", "extruder2", "extruder2"};
    struct Row {
        const char* name;
        int toolheads;  // 0 = no toolchanger
        Names hub;      // per lane, empty = the lanes state none
        Names extruder; // per lane, empty = none
        Names unit_extruders;
        Names unit_hubs;
        PathTopology shape;
        std::vector<int> tools;  // lane map fed with the lanes, empty = none
        bool lanes_last = false; // the lane frames follow the unit object
    };
    const Row rows[] = {
        {"all hub",
         0,
         {"Hub_1", "Hub_1", "Hub_1", "Hub_1"},
         {},
         {"extruder"},
         {"Hub_1"},
         PathTopology::HUB,
         {}},
        {"all direct",
         4,
         {"direct", "direct", "direct", "direct"},
         four,
         four,
         {},
         PathTopology::PARALLEL,
         {}},
        // Box Turtle lanes may say "direct_load" (#392).
        {"all direct_load",
         4,
         {"direct_load", "direct_load", "direct_load", "direct_load"},
         four,
         four,
         {},
         PathTopology::PARALLEL,
         {}},
        {"no lane frames yet", 4, {}, {}, four, {}, PathTopology::PARALLEL, {}},
        {"a hub and three extruders",
         3,
         {},
         mine,
         three,
         {"hub1"},
         PathTopology::PARALLEL,
         {0, 2, 1, 3},
         true},
        {"a hub per lane, an extruder per lane",
         4,
         {"ace_hub1", "ace_hub2", "ace_hub3", "ace_hub4"},
         four,
         four,
         {"ace_hub1", "ace_hub2", "ace_hub3", "ace_hub4"},
         PathTopology::PARALLEL,
         {0, 1, 2, 3}},
        {"a hub per lane, one extruder",
         0,
         {"Hub_1", "Hub_2", "Hub_3", "Hub_4"},
         {"extruder4", "extruder4", "extruder4", "extruder4"},
         one,
         {"Hub_1", "Hub_2", "Hub_3", "Hub_4"},
         PathTopology::HUB,
         {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        AmsBackendAfcTestHelper helper;
        helper.initialize_test_lanes_zero_based(4);
        helper.initialize_slots_from_discovery();
        if (row.toolheads) {
            helper.setup_toolchanger(row.toolheads);
        }
        auto feed_lanes = [&] {
            for (size_t i = 0; i < 4; ++i) {
                nlohmann::json lane = nlohmann::json::object();
                if (!row.hub.empty()) {
                    lane["hub"] = row.hub[i];
                }
                if (!row.extruder.empty()) {
                    lane["extruder"] = row.extruder[i];
                }
                if (!row.tools.empty()) {
                    lane["map"] = "T" + std::to_string(row.tools[i]);
                }
                if (!lane.empty()) {
                    helper.feed_afc_stepper("lane" + std::to_string(i), lane);
                }
            }
        };
        if (!row.lanes_last) {
            feed_lanes();
        }
        helper.feed_afc_state({{"units", {"HTLF HTLF_1"}}});
        helper.feed_status_update(
            {{"AFC_HTLF HTLF_1", unit_object({"lane0", "lane1", "lane2", "lane3"},
                                             row.unit_extruders, row.unit_hubs)}});

        REQUIRE(helper.get_unit_infos().size() == 1);
        CHECK(helper.get_unit_infos()[0].topology == row.shape);
        CHECK(helper.get_unit_topology(0) == row.shape);
        CHECK(helper.get_topology() == row.shape);
        if (row.lanes_last) {
            feed_lanes();
        }
        if (!row.hub.empty()) {
            const bool routed = row.hub[0].rfind("direct", 0) != 0;
            CHECK(helper.get_unit_infos()[0].lane_is_hub_routed == std::vector<bool>(4, routed));
        }
        const auto info = helper.get_system_info();
        for (size_t i = 0; i < row.tools.size(); ++i) {
            const auto* slot = info.get_slot_global(static_cast<int>(i));
            REQUIRE(slot != nullptr);
            CHECK(slot->mapped_tool == row.tools[i]);
            CHECK(slot->extruder_name == row.extruder[i]);
        }
    }
}

// A toolchanger's "Tools" unit is one lane wired straight to an extruder. On a
// single extruder it shares the nozzle with the hub unit; with several it has no
// hub on its route, and the overview must not draw one.
TEST_CASE("AFC one-lane direct unit is PARALLEL once there are several extruders",
          "[ams][afc][topology]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_zero_based(5);
    helper.initialize_slots_from_discovery();
    for (const char* lane : {"lane0", "lane1", "lane2", "lane3"}) {
        helper.feed_afc_stepper(lane, {{"hub", "Turtle_1"}, {"extruder", "extruder"}});
    }
    helper.feed_afc_stepper("lane4", {{"hub", "direct"}, {"extruder", "extruder"}});
    helper.feed_afc_state({{"units", {"Box_Turtle Turtle_1", "Toolchanger Tools"}}});
    helper.feed_status_update(
        {{"AFC_BoxTurtle Turtle_1",
          unit_object({"lane0", "lane1", "lane2", "lane3"}, {"extruder"}, {"Turtle_1"})},
         {"AFC_Toolchanger Tools", unit_object({"lane4"}, {"extruder"}, {})}});

    const auto& infos = helper.get_unit_infos();
    REQUIRE(infos.size() == 2);
    CHECK(infos[0].topology == PathTopology::HUB);
    CHECK(infos[1].lane_is_hub_routed == std::vector<bool>{false});
    CHECK(infos[1].topology == PathTopology::HUB);

    // The extruder list can arrive after the unit objects.
    helper.feed_afc_state({{"extruders", {"extruder", "extruder1", "extruder2", "extruder3"}}});
    CHECK(helper.get_unit_infos()[1].topology == PathTopology::PARALLEL);

    // A later frame routes lane3 straight to its extruder; no unit object follows.
    helper.feed_afc_stepper("lane3", {{"hub", "direct"}});
    CHECK(helper.get_unit_infos()[0].lane_is_hub_routed ==
          std::vector<bool>{true, true, true, false});
    const auto info = helper.get_system_info();
    for (const auto& [name, shape] : {std::pair{"Box_Turtle Turtle_1", PathTopology::MIXED},
                                      std::pair{"Toolchanger Tools", PathTopology::PARALLEL}}) {
        CAPTURE(name);
        const auto it = std::find_if(info.units.begin(), info.units.end(),
                                     [n = name](const AmsUnit& u) { return u.name == n; });
        REQUIRE(it != info.units.end());
        CHECK(it->topology == shape);
    }
}

TEST_CASE("AFC backend takes the current slot from any AFC_extruder's lane_loaded",
          "[ams][afc][mixed]") {
    const bool several = GENERATE(true, false);
    CAPTURE(several);
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_zero_based(12);
    helper.initialize_slots_from_discovery();
    if (several) {
        helper.feed_afc_state({{"extruders", {"extruder", "extruder4", "extruder5"}}});
        REQUIRE(helper.get_extruder_names().size() == 3);
    }
    nlohmann::json frame;
    frame[several ? "AFC_extruder extruder4" : "AFC_extruder extruder"] = {
        {"tool_start_status", true},
        {"tool_end_status", true},
        {"lane_loaded", several ? "lane4" : "lane0"}};
    if (several) {
        frame["AFC_extruder extruder5"] = {{"tool_start_status", false}, {"lane_loaded", nullptr}};
    }
    helper.feed_status_update(frame);

    CHECK(helper.get_system_info().current_slot == (several ? 4 : 0));
    if (!several) {
        CHECK(helper.get_tool_start_sensor());
        CHECK(helper.get_tool_end_sensor());
    }
}

TEST_CASE("AFC backend still takes units sent as objects, as a plain hub system",
          "[ams][afc][mixed][backward_compat]") {
    AmsBackendAfcTestHelper helper;
    CHECK(helper.get_topology() == PathTopology::HUB);
    helper.initialize_test_lanes_with_slots(4);
    const nlohmann::json turtle = {{"name", "Box Turtle 1"},
                                   {"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                                   {"connected", true}};
    helper.feed_afc_state({{"units", nlohmann::json::array({turtle})}, {"current_state", "Idle"}});

    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].name == "Box Turtle 1");
    CHECK(info.units[0].slot_count == 4);
    CHECK(helper.get_unit_infos().empty());
    for (const int unit : {0, 1, -1, 99}) {
        CAPTURE(unit);
        CHECK(helper.get_unit_topology(unit) == PathTopology::HUB);
    }
    CHECK(helper.get_action() == AmsAction::IDLE);

    // Beside a string unit, only the string one gets a unit record.
    helper.feed_afc_state({{"units", nlohmann::json::array({"OpenAMS AMS_1", turtle})}});
    REQUIRE(helper.get_unit_infos().size() == 1);
    CHECK(helper.get_unit_infos()[0].name == "AMS_1");
}

// LANE_UNLOAD names the lane by its AFC name, for any lane including one other
// than the loaded slot; a slot outside the lanes is refused, and so is any lane
// while the backend is not running.
TEST_CASE("AFC eject_lane sends LANE_UNLOAD for a valid lane", "[ams][afc][eject]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);

    SECTION("not running") {
        CHECK(helper.eject_lane(0).result == AmsResult::NOT_CONNECTED);
        CHECK(helper.captured_gcodes.empty());
    }

    helper.set_running(true);
    SECTION("first lane") {
        // An eject is one move: the step bar shows nothing while it runs.
        helper.defer_lane_unload_complete = true;
        REQUIRE_FALSE(operation_step_model(helper, StepOperationType::UNLOAD).suppressed);
        REQUIRE(helper.eject_lane(0).success());
        CHECK(helper.has_gcode("LANE_UNLOAD LANE=lane1"));
        CHECK(operation_step_model(helper, StepOperationType::UNLOAD).suppressed);
        CHECK(operation_step_model(helper, StepOperationType::LOAD_FRESH).suppressed);
        // The lane being ejected is the working lane; the path's active lane stays the seated.
        CHECK(helper.get_system_info().operation_working_slot == 0);
        CHECK(helper.get_system_info().path_active_slot() == -1);
        helper.complete_pending_unload();
        CHECK_FALSE(operation_step_model(helper, StepOperationType::UNLOAD).suppressed);
        CHECK(helper.get_system_info().operation_working_slot == -1);
    }
    SECTION("out of range") {
        CHECK(helper.eject_lane(99).result == AmsResult::INVALID_SLOT);
        CHECK(helper.captured_gcodes.empty());
    }
}

// AFC's own cmd_LANE_UNLOAD decides whether to refuse, and AFC's maintainer asked
// us not to gate their macros (prestonbrown/helixscreen#1258); there is no
// reliable AFC version to mirror its rules by either. Every case here is a state
// AFC may refuse, keyed on lane_loaded, hub routing or is_standalone, and every
// one must dispatch.

// AFC's own cmd_LANE_UNLOAD decides whether to refuse, and its maintainer asked
// us not to gate their macros (#1258). Each state here is one AFC may refuse.
TEST_CASE("AFC eject_lane dispatches regardless of upstream refusal conditions",
          "[ams][afc][eject]") {
    using H = AmsBackendAfcTestHelper;
    struct Row {
        const char* name;
        std::function<void(H&)> state;
        int slot;
    };
    const Row rows[] = {
        {"another lane is loaded",
         [](H& h) {
             h.set_filament_loaded(true);
             h.set_current_slot(0);
         },
         2},
        {"seated at its own extruder",
         [](H& h) { h.set_extruder_lane_loaded("extruder", "lane1"); }, 0},
        {"routed direct", [](H& h) { h.set_lane_hub_routing("lane1", "direct"); }, 0},
        {"standalone extruder holding nothing",
         [](H& h) {
             h.report_extruder_standalone("extruder", true);
             h.set_extruder_lane_loaded("extruder", "");
         },
         0},
        {"the loaded slot itself",
         [](H& h) {
             h.set_filament_loaded(true);
             h.set_current_slot(1);
         },
         1},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        H helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_running(true);
        row.state(helper);
        CHECK(helper.eject_lane(row.slot).success());
        CHECK(helper.has_gcode("LANE_UNLOAD LANE=lane" + std::to_string(row.slot + 1)));
    }
}

namespace {
// A frame lets the backend see the hub reading; the hold it starts is then backdated past
// AFC's settle, as if the reading had stood that long.
void hold_hub_strand(AmsBackendAfcTestHelper& helper) {
    helper.feed_afc_state({{"current_state", "Idle"}});
    auto& since = AfcTestAccess::hub_strand_since(helper);
    REQUIRE(since.has_value());
    since = *since - std::chrono::seconds(3);
}
} // namespace

// Filament at a sensor that no lane accounts for is a fault there, named on the
// status line, unless a lane, the bypass or a running operation owns it.
TEST_CASE("AFC filament no lane owns is a fault at the sensor that reads it",
          "[ams][afc][hub_strand][toolhead_strand]") {
    using H = AmsBackendAfcTestHelper;
    auto loaded = [](H& h) { h.feed_afc_state({{"current_load", "lane1"}}); };
    auto bypass = [](H& h) { h.feed_afc_state({{"bypass_state", true}}); };
    struct Row {
        const char* name;
        bool at_hub; // else at the toolhead
        std::function<void(H&)> change;
        bool fault;
        bool idle_line; // the status line reads "Idle" again
    };
    const Row rows[] = {
        {"hub, unowned", true, [](H&) {}, true, false},
        {"hub, a lane is loaded", true, loaded, false, true},
        {"hub, loading", true, [](H& h) { h.feed_afc_state({{"current_state", "Loading"}}); },
         false, false},
        {"hub, bypass engaged", true, bypass, false, false},
        {"hub reads clear", true, [](H& h) { h.set_hub_sensor("Turtle_1", false); }, false, true},
        {"toolhead, unowned", false, [](H&) {}, true, false},
        {"toolhead, a lane is loaded", false, loaded, false, true},
        {"toolhead, bypass engaged", false, bypass, false, false},
        {"toolhead, loading", false, [](H& h) { h.feed_afc_state({{"current_state", "Loading"}}); },
         false, false},
        {"toolhead, unloading", false,
         [](H& h) { h.feed_afc_state({{"current_state", "Unloading"}}); }, false, false},
        {"toolhead, an eject queued", false,
         [](H& h) {
             h.defer_lane_unload_complete = true;
             REQUIRE(h.eject_lane(1).success());
         },
         false, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        H helper;
        helper.initialize_test_lanes_with_slots(4);
        helper.set_running(true);
        for (int i = 1; i <= 4; ++i) {
            helper.set_lane_hub_routing("lane" + std::to_string(i), "Turtle_1");
        }
        // A load that failed: AFC still names the lane it worked on.
        helper.feed_afc_state(
            {{"current_state", "Idle"}, {"current_load", nullptr}, {"current_lane", "lane2"}});
        if (row.at_hub) {
            helper.set_hub_sensor("Turtle_1", true);
            hold_hub_strand(helper);
        } else {
            helper.set_tool_start_sensor(true);
        }
        row.change(helper);

        const PathSegment at = row.at_hub ? PathSegment::HUB : PathSegment::TOOLHEAD;
        CHECK(helper.infer_error_segment() == (row.fault ? at : PathSegment::NONE));
        const std::string detail = helper.get_system_info().operation_detail;
        if (row.fault) {
            CHECK_FALSE(detail.empty());
            CHECK(detail != "Idle");
        }
        if (row.idle_line) {
            CHECK(detail == "Idle");
        }
    }

    // Both sensors reading one strand: the hub's line wins, the toolhead stays
    // the fault.
    H helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    helper.feed_afc_state({{"current_state", "Idle"}, {"current_load", nullptr}});
    helper.set_tool_start_sensor(true);
    const std::string head_only = helper.get_system_info().operation_detail;
    helper.set_lane_hub_routing("lane1", "Turtle_1");
    helper.set_hub_sensor("Turtle_1", true);
    hold_hub_strand(helper);
    CHECK(helper.infer_error_segment() == PathSegment::TOOLHEAD);
    CHECK(helper.get_system_info().operation_detail != head_only);
}

TEST_CASE("AFC hub fault waits out a transient and mirrors AFC's hub-clear check",
          "[ams][afc][hub_strand]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    helper.feed_afc_state({{"current_state", "Idle"}, {"current_load", nullptr}});

    SECTION("the V0: a hub its lanes load through reads a strand, and holds it") {
        for (int i = 1; i <= 4; ++i)
            helper.set_lane_hub_routing("lane" + std::to_string(i), "Ace2_1");
        helper.set_hub_sensor("Ace2_1", true);
        helper.feed_afc_state({{"current_state", "Idle"}});
        // A filament crossing the sensor, an insertion or a settle: not yet a fault.
        CHECK(helper.infer_error_segment() == PathSegment::NONE);
        hold_hub_strand(helper);
        CHECK(helper.infer_error_segment() == PathSegment::HUB);
    }
    SECTION("the transient clears before the hold: never a fault") {
        helper.set_lane_hub_routing("lane1", "Ace2_1");
        helper.set_hub_sensor("Ace2_1", true);
        helper.feed_afc_state({{"current_state", "Idle"}});
        helper.set_hub_sensor("Ace2_1", false);
        helper.feed_afc_state({{"current_state", "Idle"}});
        CHECK_FALSE(AfcTestAccess::hub_strand_since(helper).has_value());
        CHECK(helper.infer_error_segment() == PathSegment::NONE);
    }
    SECTION("OpenAMS: a bay staged at its own hub, which reads clear at rest") {
        // AFC_OpenAMS: "0 at idle is correct: filament is staged clear of the junction".
        for (int i = 1; i <= 4; ++i)
            helper.set_lane_hub_routing("lane" + std::to_string(i), "Hub_" + std::to_string(i));
        helper.set_lane_load_sensor(0, true);
        helper.set_hub_sensor("Hub_1", false);
        helper.feed_afc_state({{"current_state", "Idle"}});
        CHECK(helper.infer_error_segment() == PathSegment::NONE);
    }
    SECTION("a hub no lane loads through refuses nothing") {
        helper.set_hub_sensor("Spare_hub", true);
        helper.feed_afc_state({{"current_state", "Idle"}});
        CHECK(AfcTestAccess::hub_strand_since(helper) == std::nullopt);
        CHECK(helper.infer_error_segment() == PathSegment::NONE);
    }
}

namespace {
// A hub routed to four lanes reads filament while nothing is loaded.
void strand_the_hub(AmsBackendAfcTestHelper& helper) {
    helper.initialize_test_lanes_with_slots(4);
    helper.set_running(true);
    for (int i = 1; i <= 4; ++i)
        helper.set_lane_hub_routing("lane" + std::to_string(i), "Turtle_1");
    helper.set_hub_sensor("Turtle_1", true);
    helper.feed_afc_state({{"current_state", "Idle"}, {"current_load", nullptr}});
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "AFC strand faults wait while a print holds the machine",
                 "[ams][afc][hub_strand][toolhead_strand]") {
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    PrinterState state;
    state.init_subjects(false);
    MoonrakerAPIMock api(client, state);
    helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
    AmsBackendAfcTestHelper helper(&api, nullptr);
    AfcTestAccess::watch_print_lifecycle(helper);

    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    process_lvgl(10);
    strand_the_hub(helper);
    REQUIRE_FALSE(AfcTestAccess::hub_strand_since(helper).has_value());

    // The print ending, with no AFC frame after it, starts the hold.
    helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
    process_lvgl(10);
    REQUIRE(AfcTestAccess::hub_strand_since(helper).has_value());
    auto& since = AfcTestAccess::hub_strand_since(helper);
    since = *since - std::chrono::seconds(3);
    CHECK(helper.infer_error_segment() == PathSegment::HUB);

    helper.set_tool_start_sensor(true);
    REQUIRE(helper.infer_error_segment() == PathSegment::TOOLHEAD);
    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    CHECK(helper.infer_error_segment() == PathSegment::NONE);
    helper.set_tool_start_sensor(false);
    CHECK(helper.infer_error_segment() == PathSegment::NONE);
    helix::test::set_wire_state(state, helix::PrintJobState::STANDBY);
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC hub fault raises itself once the strand has held",
                 "[ams][afc][hub_strand][slow]") {
    AmsBackendAfcTestHelper helper;
    helper.install_event_tracker();
    strand_the_hub(helper);
    REQUIRE(AfcTestAccess::hub_strand_since(helper).has_value());
    CHECK(helper.infer_error_segment() == PathSegment::NONE);
    helper.emitted_events.clear();

    // Real time: the hold is measured on the steady clock, and only the one-shot timer
    // republishes state once it has passed. No AFC frame follows.
    const bool republished =
        wait_until([&] { return helper.has_event(AmsBackend::EVENT_STATE_CHANGED); }, 4000, 20);
    REQUIRE(republished);
    CHECK(helper.infer_error_segment() == PathSegment::HUB);
}
