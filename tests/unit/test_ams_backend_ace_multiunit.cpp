// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The ACEPRO driver publishes one `ace_instance_N` object per physical unit and
// a slotless `ace` manager. Every instance is its own unit of the system.

#include "ui_test_utils.h"

#include "../test_helpers/mock_printer.h"
#include "ams_backend_ace.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "fake_moonraker_client.h"
#include "filament_chip_model.h"
#include "filament_mapper.h"
#include "filament_op_dispatch.h"
#include "filament_op_execute.h"
#include "lvgl_ui_test_fixture.h"
#include "moonraker_types.h"
#include "print_start_inputs.h"
#include "printer_discovery.h"
#include "test_helpers/ace_backend_test_helper.h"
#include "test_helpers/ace_test_access.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/registered_backend.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <any>
#include <functional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AceTestAccess;
using helix::AmsAction;
using helix::AmsBackendAce;
using helix::PathSegment;
using helix::SlotStatus;

using json = nlohmann::json;
using namespace ace_fixtures;

namespace {

constexpr uint32_t kUnit0Slot0Color = 0x00E676;
constexpr uint32_t kUnit1Color = 0x3F51B5;

void send_frame(AmsBackendAceTestHelper& helper, const json& frame) {
    helper.test_handle_status_update({{"params", json::array({frame, 6000.0})}});
}

json manager_delta(const json& fields) {
    return json{{"ace", fields}};
}

json unit_delta(int unit, const json& fields) {
    json frame = json::object();
    frame["ace_instance_" + std::to_string(unit)] = fields;
    return frame;
}

json second_unit_slots() {
    return make_acepro_second_unit_object()["slots"];
}

helix::PrinterDiscovery ace_discovery(int unit_count) {
    json objects = json::array({"ace", "extruder", "heater_bed"});
    for (int n = 0; n < unit_count; ++n) {
        objects.push_back("ace_instance_" + std::to_string(n));
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

// Bootstraps the backend onto @p unit_count units the way Moonraker answers the
// initial query: only the objects the query named come back. Unit N numbers its
// tools 4N..4N+3; the first @p ace_pro_units units are ACE Pros, the rest ACE 2s.
void start_units(AmsBackendAceTestHelper& helper, helix::test::FakeMoonrakerClient& client,
                 int unit_count, int current_index, int ace_pro_units = 1,
                 const std::function<void(json&)>& edit = nullptr) {
    helper.test_on_started();
    REQUIRE_FALSE(client.rpc_calls.empty());
    const auto call = client.rpc_calls.back();
    REQUIRE(call.method == "printer.objects.query");
    REQUIRE(call.success_cb);

    json response = make_acepro_objects_query_response(current_index);
    json& status = response["result"]["status"];
    status["ace"]["ace_instances"] = unit_count;
    for (int unit = 1; unit < unit_count; ++unit) {
        json object = make_acepro_second_unit_object();
        object["instance"] = unit;
        if (unit < ace_pro_units) {
            object["protocol"] = "ace1_json";
            object["model"] = "Anycubic Color Engine Pro";
        }
        for (int i = 0; i < 4; ++i) {
            object["slots"][static_cast<size_t>(i)]["tool"] = 4 * unit + i;
        }
        status["ace_instance_" + std::to_string(unit)] = object;
    }
    if (edit) {
        edit(status);
    }

    json answered = json::object();
    for (const auto& [name, object] : status.items()) {
        if (call.params["objects"].contains(name)) {
            answered[name] = object;
        }
    }
    response["result"]["status"] = answered;
    call.success_cb(response);
    helix::ui::UpdateQueue::instance().drain();
}

// A fixture owning the client and a backend that accepts commands.
struct UnitsFixture : LVGLTestFixture {
    helix::test::FakeMoonrakerClient client;
    AmsBackendAceTestHelper helper{&client};

    void start(int unit_count, int current_index, int ace_pro_units = 1,
               const std::function<void(json&)>& edit = nullptr) {
        start_units(helper, client, unit_count, current_index, ace_pro_units, edit);
    }
    helix::AmsSystemInfo info() const {
        return helper.get_test_system_info();
    }
};

} // namespace

TEST_CASE_METHOD(UnitsFixture, "ACE each instance is its own unit",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    const auto sys = info();
    REQUIRE(sys.units.size() == 2);
    REQUIRE(sys.total_slots == 8);
    CHECK(sys.units[0].first_slot_global_index == 0);
    CHECK(sys.units[1].first_slot_global_index == 4);
    CHECK(sys.units[1].slot_count == 4);
    CHECK(sys.units[1].unit_index == 1);
    for (int i = 0; i < 4; ++i) {
        CHECK(sys.units[1].slots[static_cast<size_t>(i)].global_index == 4 + i);
    }
    CHECK(helper.get_slot_info(5).material == "ABS");
    CHECK(helper.get_slot_info(5).color_rgb == kUnit1Color);
    CHECK(helper.get_slot_info(0).material == "PLA");
    CHECK(helper.get_slot_info(0).color_rgb == kUnit0Slot0Color);

    REQUIRE(sys.units[0].environment);
    REQUIRE(sys.units[1].environment);
    CHECK(sys.units[0].environment->temperature_c == 34.0f);
    CHECK(sys.units[1].environment->temperature_c == 51.0f);
    CHECK(sys.units[1].environment->humidity_pct == 61.0f);
}

TEST_CASE_METHOD(UnitsFixture, "ACE all units feed one toolhead through one hub",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    const auto layout = ams_draw::compute_system_tool_layout(info(), &helper);
    REQUIRE(layout.units.size() == 2);
    CHECK(layout.total_physical_tools == 1);
    CHECK(layout.units[0].tool_count == 1);
    CHECK(layout.units[1].tool_count == 1);
    CHECK(layout.units[0].first_physical_tool == layout.units[1].first_physical_tool);
    CHECK(layout.hub_groups.size() == 1);
    CHECK(layout.units[0].hub_group == layout.units[1].hub_group);
}

TEST_CASE_METHOD(UnitsFixture, "ACE three units number their slots in a row",
                 "[ams][ace][multiunit][acepro]") {
    start(3, 10);
    const auto sys = info();
    REQUIRE(sys.units.size() == 3);
    REQUIRE(sys.total_slots == 12);
    CHECK(sys.units[2].first_slot_global_index == 8);
    CHECK(sys.current_slot == 10);
    CHECK(helper.get_slot_info(10).status == SlotStatus::LOADED);
    CHECK(helper.get_slot_info(10).material == "ABS");
}

TEST_CASE_METHOD(UnitsFixture, "ACE second-unit delta updates the second unit only",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    json slots = second_unit_slots();
    slots[0]["material"] = "PETG";
    slots[0]["color"] = json::array({255, 0, 0});
    send_frame(helper, unit_delta(1, json{{"slots", slots}, {"temp", 52}}));

    CHECK(helper.get_slot_info(4).material == "PETG");
    CHECK(helper.get_slot_info(4).color_rgb == 0xFF0000u);
    CHECK(helper.get_dryer_info(1).current_temp_c == 52.0f);
    CHECK(helper.get_slot_info(0).material == "PLA");
    CHECK(helper.get_dryer_info(0).current_temp_c == 34.0f);
}

TEST_CASE_METHOD(UnitsFixture, "ACE toolchange to a tool on the second unit",
                 "[ams][ace][multiunit][acepro]") {
    start(2, 0);
    REQUIRE(info().current_slot == 0);

    send_frame(helper, manager_delta(json{{"target_index", 5}, {"toolchange_in_progress", true}}));
    CHECK(info().action == AmsAction::UNLOADING);
    CHECK(info().pending_target_slot == 5);
    CHECK(info().path_active_slot() == 0);

    send_frame(helper, manager_delta(json{{"toolhead_sensor", false}}));
    send_frame(helper, manager_delta(json{{"rdm_sensor", false}}));
    CHECK(info().action == AmsAction::LOADING);
    CHECK(info().path_active_slot() == 5);

    json slots = second_unit_slots();
    slots[1]["status"] = "feeding";
    send_frame(helper, unit_delta(1, json{{"status", "busy"}, {"slots", slots}}));
    send_frame(helper, manager_delta(json{{"rdm_sensor", true}}));
    send_frame(helper, manager_delta(json{{"toolhead_sensor", true}}));
    CHECK(info().action == AmsAction::LOADING);
    CHECK(info().path_active_slot() == 5);
    CHECK(helper.get_slot_info(0).material == "PLA");

    send_frame(helper, manager_delta(json{{"current_index", 5}, {"target_index", -1}}));
    const auto sys = info();
    CHECK(sys.action == AmsAction::IDLE);
    CHECK(sys.current_slot == 5);
    CHECK(sys.current_tool == 5);
    CHECK(sys.filament_loaded);
    CHECK(helper.get_slot_info(5).status == SlotStatus::LOADED);
    CHECK(helper.get_slot_info(0).status != SlotStatus::LOADED);
    CHECK(helper.get_filament_segment() == PathSegment::NOZZLE);
    CHECK(helper.get_slot_filament_segment(5) == PathSegment::NOZZLE);
}

TEST_CASE_METHOD(UnitsFixture, "ACE unit keeps its humidity through a frame without it",
                 "[ams][ace][multiunit][acepro]") {
    start(2, 0);
    REQUIRE(info().units.size() > 1);
    REQUIRE(info().units[1].environment);
    REQUIRE(info().units[1].environment->has_humidity);

    json slots = second_unit_slots();
    slots[1]["status"] = "feeding";
    send_frame(helper, unit_delta(1, json{{"status", "busy"}, {"slots", slots}}));

    const auto sys = info();
    REQUIRE(sys.units.size() > 1);
    REQUIRE(sys.units[1].environment);
    CHECK(sys.units[1].environment->humidity_pct == 61.0f);
    CHECK(sys.units[1].environment->temperature_c == 51.0f);
}

TEST_CASE_METHOD(UnitsFixture, "ACE load started here retracts the seated tool first",
                 "[ams][ace][multiunit][acepro]") {
    start(2, 7);
    helper.set_running(true);
    REQUIRE(helper.load_filament(4).success());

    send_frame(helper, manager_delta(json{{"target_index", 4}, {"toolchange_in_progress", true}}));
    const auto sys = info();
    CHECK(sys.pending_target_slot == 4);
    CHECK(sys.action == AmsAction::UNLOADING);
    CHECK(sys.path_active_slot() == 7);
}

TEST_CASE_METHOD(UnitsFixture, "ACE load with a tool seated is planned as a toolchange",
                 "[ams][ace][multiunit][acepro]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> reg{&client};
    AmsBackendAceTestHelper& backend = *reg;
    start_units(backend, client, 2, 7);

    helix::AmsSystemInfo sys;
    auto caps = helix::ui::read_backend_caps(&backend, sys, 3);
    auto plan = helix::ui::plan_load(sys, caps, 3, false, false);
    CHECK(plan.ams_call == helix::ui::AmsCall::ChangeTool);
    CHECK(plan.ams_arg == 3);

    start_units(backend, client, 2, -1);
    caps = helix::ui::read_backend_caps(&backend, sys, 3);
    plan = helix::ui::plan_load(sys, caps, 3, false, false);
    CHECK(plan.ams_call == helix::ui::AmsCall::Load);
    CHECK(plan.ams_arg == 3);
}

TEST_CASE_METHOD(UnitsFixture, "ACE unit reporting late keeps the other units' slots",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1, 1, [](json& status) { status["ace_instance_0"].erase("slots"); });
    auto sys = info();
    REQUIRE(sys.units.size() == 2);
    CHECK_FALSE(sys.units[0].connected);
    CHECK(sys.units[1].first_slot_global_index == 4);
    CHECK(helper.get_slot_info(5).color_rgb == kUnit1Color);

    send_frame(helper, unit_delta(0, make_acepro_instance_object()));
    sys = info();
    CHECK(sys.units[0].connected);
    CHECK(sys.units[1].first_slot_global_index == 4);
    CHECK(helper.get_slot_info(5).color_rgb == kUnit1Color);
    CHECK(helper.get_slot_info(0).color_rgb == kUnit0Slot0Color);
}

TEST_CASE_METHOD(UnitsFixture, "ACE seats a tool whose unit reports after the manager",
                 "[ams][ace][multiunit][acepro]") {
    start(1, 5);
    auto sys = info();
    CHECK(sys.current_tool == 5);
    CHECK(sys.current_slot == -1);

    send_frame(helper, unit_delta(1, make_acepro_second_unit_object()));
    sys = info();
    CHECK(sys.current_tool == 5);
    CHECK(sys.current_slot == 5);
    CHECK(helper.get_slot_info(5).status == SlotStatus::LOADED);
    CHECK(helper.get_slot_info(4).status != SlotStatus::LOADED);
}

TEST_CASE_METHOD(UnitsFixture, "ACE restart during a load drops the load",
                 "[ams][ace][multiunit][acepro]") {
    start(2, 7);
    helper.set_running(true);
    REQUIRE(helper.load_filament(4).success());

    start(2, 7);
    CHECK(info().action == AmsAction::IDLE);

    send_frame(helper, manager_delta(json{{"target_index", 4}, {"toolchange_in_progress", true}}));
    send_frame(helper, manager_delta(json{{"current_index", 4}, {"target_index", -1}}));
    CHECK(info().action == AmsAction::IDLE);
}

TEST_CASE_METHOD(UnitsFixture, "ACE ignores an instance number past the unit limit",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    send_frame(helper, unit_delta(100000, json{{"slots", second_unit_slots()}}));
    REQUIRE(info().units.size() == 2);
}

TEST_CASE_METHOD(UnitsFixture, "ACE refuses a load the driver named no tool for",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1, 1, [](json& status) { status["ace_instance_1"]["slots"][1].erase("tool"); });
    helper.set_running(true);
    helper.captured_gcodes.clear();
    CHECK_FALSE(helper.load_filament(5).success());
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE_METHOD(UnitsFixture, "ACE dryer refuses a unit the driver does not have",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    helper.set_running(true);
    helper.captured_gcodes.clear();
    CHECK_FALSE(helper.start_drying(50.0f, 60, -1, -1).success());
    CHECK_FALSE(helper.start_drying(50.0f, 60, -1, 2).success());
    CHECK_FALSE(helper.stop_drying(2).success());
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE_METHOD(UnitsFixture, "ACE load with a tool seated starts by unloading",
                 "[ams][ace][multiunit][acepro]") {
    start(2, 7);
    helper.set_running(true);
    REQUIRE(helper.load_filament(4).success());
    const auto sys = info();
    CHECK(sys.action == AmsAction::UNLOADING);
    CHECK(sys.path_active_slot() == 7);
}

TEST_CASE_METHOD(UnitsFixture, "ACE publishes the driver's tool map",
                 "[ams][ace][multiunit][acepro]") {
    SECTION("tools numbered like slots") {
        start(2, -1);
        const auto sys = info();
        REQUIRE(sys.tool_to_slot_map.size() == 8);
        CHECK(sys.tool_to_slot_map[5] == 5);
        CHECK_FALSE(helix::ui::tool_badges_add_information(sys.tool_to_slot_map, sys.total_slots));
    }

    SECTION("tools numbered apart from slots") {
        start(1, -1, 1, [](json& status) {
            for (int i = 0; i < 4; ++i) {
                status["ace_instance_0"]["slots"][static_cast<size_t>(i)]["tool"] = 4 + i;
            }
        });
        const auto sys = info();
        REQUIRE(sys.tool_to_slot_map.size() > 6);
        CHECK(sys.tool_to_slot_map[6] == 2);
        CHECK(helix::ui::tool_badges_add_information(sys.tool_to_slot_map, sys.total_slots));
    }
}

TEST_CASE_METHOD(UnitsFixture, "ACE tracks each unit's connection",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1, 1,
          [](json& status) { status["ace_instance_1"]["connection_state"] = "initializing"; });
    REQUIRE(info().units.size() > 1);
    REQUIRE(info().units[0].connected);
    REQUIRE_FALSE(info().units[1].connected);

    send_frame(helper, unit_delta(1, json{{"connection_state", "connected"}}));
    CHECK(info().units[1].connected);

    SECTION("each state that is not connected") {
        const std::string state =
            GENERATE(as<std::string>{}, "initializing", "connecting", "reconnecting", "disabled");
        CAPTURE(state);
        send_frame(helper, unit_delta(1, json{{"connection_state", state}}));
        CHECK_FALSE(info().units[1].connected);
    }

    SECTION("a frame that does not restate the link leaves it") {
        send_frame(helper, unit_delta(1, json{{"connection_state", "reconnecting"}}));
        send_frame(helper, unit_delta(1, json{{"slots", second_unit_slots()}}));
        CHECK_FALSE(info().units[1].connected);
    }

    SECTION("a state word the reader does not know claims nothing") {
        send_frame(helper, unit_delta(1, json{{"connection_state", "unknown"}}));
        CHECK(info().units[1].connected);
    }
}

TEST_CASE_METHOD(UnitsFixture, "ACE idle unit does not clear another unit's action",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    json frame = json::object();
    frame["ace_instance_0"] = json{{"status", "loading"}};
    frame["ace_instance_1"] = json{{"status", "ready"}};
    send_frame(helper, frame);
    CHECK(info().action == AmsAction::LOADING);

    send_frame(helper, unit_delta(0, json{{"status", "ready"}}));
    CHECK(info().action == AmsAction::IDLE);
}

TEST_CASE_METHOD(UnitsFixture, "ACE dryer commands name the unit",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    helper.set_running(true);
    helper.captured_gcodes.clear();
    REQUIRE(helper.start_drying(50.0f, 60, -1, 1).success());
    REQUIRE(helper.stop_drying(1).success());
    REQUIRE(helper.stop_drying(0).success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{
                                        "ACE_START_DRYING INSTANCE=1 TEMP=50 DURATION=60",
                                        "ACE_STOP_DRYING INSTANCE=1",
                                        "ACE_STOP_DRYING INSTANCE=0",
                                    });
}

TEST_CASE_METHOD(UnitsFixture, "ACE tool numbers map to the slots that carry them",
                 "[ams][ace][multiunit][acepro]") {
    start(1, 6, 1, [](json& status) {
        for (int i = 0; i < 4; ++i) {
            status["ace_instance_0"]["slots"][static_cast<size_t>(i)]["tool"] = 4 + i;
        }
    });
    auto sys = info();
    CHECK(sys.current_tool == 6);
    CHECK(sys.current_slot == 2);
    CHECK(helper.get_slot_info(2).status == SlotStatus::LOADED);

    send_frame(helper, manager_delta(json{{"target_index", 5}}));
    CHECK(info().pending_target_slot == 1);
    send_frame(helper, manager_delta(json{{"target_index", -1}}));

    helper.set_running(true);
    helper.captured_gcodes.clear();
    REQUIRE(helper.load_filament(3).success());
    REQUIRE_FALSE(helper.captured_gcodes.empty());
    CHECK(helper.captured_gcodes.back() == "ACE_CHANGE_TOOL TOOL=7");
}

TEST_CASE_METHOD(UnitsFixture, "ACE units are named for their protocol",
                 "[ams][ace][multiunit][acepro]") {
    start(3, -1, 1);
    auto sys = info();
    REQUIRE(sys.units.size() == 3);
    CHECK(sys.units[0].display_name == "ACE Pro");
    CHECK(sys.units[1].display_name == "ACE Pro 2");
    CHECK(sys.units[2].display_name == "ACE Pro 2 #2");
    CHECK(sys.units[0].name == "Anycubic Color Engine Pro");

    SECTION("a model changes the name but not the display name") {
        send_frame(helper, unit_delta(2, json{{"model", "ACE2 (Shared Bus)"}}));
        sys = info();
        CHECK(sys.units[2].name == "ACE2 (Shared Bus)");
        CHECK(sys.units[2].display_name == "ACE Pro 2 #2");
    }

    SECTION("an unknown protocol is never shown") {
        send_frame(helper, unit_delta(2, json{{"protocol", "ace9_future"}}));
        REQUIRE(info().units.size() > 2);
        CHECK(info().units[2].display_name == "ACE Pro #2");
    }
}

TEST_CASE_METHOD(UnitsFixture, "ACE Pro units of one protocol are numbered",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1, 2);
    const auto sys = info();
    REQUIRE(sys.units.size() > 1);
    CHECK(sys.units[0].display_name == "ACE Pro");
    CHECK(sys.units[1].display_name == "ACE Pro #2");
}

TEST_CASE_METHOD(UnitsFixture, "ACE each unit keeps its firmware",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    auto sys = info();
    REQUIRE(sys.units.size() > 1);
    CHECK(sys.units[0].firmware_version == "V1.3.856");
    CHECK(sys.units[1].firmware_version == "V2.0.7");
    CHECK(sys.version == "V1.3.856");

    send_frame(helper, unit_delta(1, json{{"firmware", "V2.1.0"}}));
    sys = info();
    CHECK(sys.units[0].firmware_version == "V1.3.856");
    CHECK(sys.units[1].firmware_version == "V2.1.0");
    CHECK(sys.version == "V1.3.856");
}

TEST_CASE_METHOD(UnitsFixture, "ACE six daisy-chained units", "[ams][ace][multiunit][acepro]") {
    helper.set_discovery(ace_discovery(6));
    start(6, 17, 2);
    const auto sys = info();
    REQUIRE(sys.units.size() == 6);
    REQUIRE(sys.total_slots == 24);
    CHECK(sys.units[5].first_slot_global_index == 20);
    const std::vector<std::string> names = {"ACE Pro",      "ACE Pro #2",   "ACE Pro 2",
                                            "ACE Pro 2 #2", "ACE Pro 2 #3", "ACE Pro 2 #4"};
    for (size_t i = 0; i < names.size(); ++i) {
        CHECK(sys.units[i].display_name == names[i]);
    }
    CHECK(sys.current_slot == 17);
    CHECK(helper.get_slot_info(17).status == SlotStatus::LOADED);

    const auto layout = ams_draw::compute_system_tool_layout(sys, &helper);
    CHECK(layout.total_physical_tools == 1);
    CHECK(layout.hub_groups.size() == 1);
}

TEST_CASE_METHOD(UnitsFixture, "ACE endless spool groups slots on every unit",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    send_frame(helper, manager_delta(json{{"endless_spool_enabled", true},
                                          {"endless_spool_match_mode", "exact"}}));
    const auto config = helper.get_endless_spool_config();
    bool found = false;
    for (const auto& group : config.groups) {
        if (std::find(group.members.begin(), group.members.end(), 4) != group.members.end()) {
            found = true;
            CHECK(group.members == std::vector<int>{4, 5, 6, 7});
        }
    }
    CHECK(found);
}

TEST_CASE_METHOD(UnitsFixture, "ACE clears a second unit's slot override",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Overture";
    AceTestAccess::seed_override(helper, 5, ovr);
    REQUIRE(AceTestAccess::get_override(helper, 5));
    helper.clear_slot_override(5);
    CHECK_FALSE(AceTestAccess::get_override(helper, 5));
}

TEST_CASE_METHOD(UnitsFixture, "ACE tool change finds the driver's tool",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1, 1, [](json& status) {
        for (int i = 0; i < 4; ++i) {
            status["ace_instance_1"]["slots"][static_cast<size_t>(i)]["tool"] = 10 + i;
        }
    });
    helper.set_running(true);
    helper.captured_gcodes.clear();
    REQUIRE(helper.change_tool(11).success());
    REQUIRE_FALSE(helper.captured_gcodes.empty());
    CHECK(helper.captured_gcodes.back() == "ACE_CHANGE_TOOL TOOL=11");
}

TEST_CASE_METHOD(UnitsFixture, "ACE refuses a tool no slot carries",
                 "[ams][ace][multiunit][acepro]") {
    // Slot 5 exists, but it carries tool 11: tool 5 names no slot at all.
    start(2, -1, 1, [](json& status) {
        for (int i = 0; i < 4; ++i) {
            status["ace_instance_1"]["slots"][static_cast<size_t>(i)]["tool"] = 10 + i;
        }
    });
    helper.set_running(true);
    helper.captured_gcodes.clear();
    CHECK_FALSE(helper.change_tool(5).success());
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE_METHOD(UnitsFixture, "ACE load from here ends with its ack or its error",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    helper.set_running(true);
    REQUIRE(helper.load_filament(4).success());
    REQUIRE(info().action == AmsAction::LOADING);

    SECTION("ack") {
        REQUIRE(helper.pending_ack != nullptr);
        helper.pending_ack();
    }
    SECTION("error") {
        REQUIRE(helper.pending_error != nullptr);
        helper.pending_error(MoonrakerError{});
    }
    helix::ui::UpdateQueue::instance().drain();
    CHECK(info().action == AmsAction::IDLE);

    send_frame(helper, manager_delta(json{{"target_index", 1}}));
    CHECK(info().action == AmsAction::LOADING);
    send_frame(helper, manager_delta(json{{"target_index", -1}}));
    CHECK(info().action == AmsAction::IDLE);
}

TEST_CASE_METHOD(UnitsFixture, "ACE ignores a slot tool number out of range",
                 "[ams][ace][multiunit][acepro]") {
    const json bad = GENERATE(json(1000000), json(-3), json(64), json("5"), json(2.5));
    CAPTURE(bad.dump());
    start(1, -1, 1, [&bad](json& status) { status["ace_instance_0"]["slots"][1]["tool"] = bad; });
    const auto sys = info();
    CHECK(helper.get_slot_info(1).mapped_tool == -1);
    CHECK(sys.tool_to_slot_map.size() <= 4);
    helper.set_running(true);
    CHECK_FALSE(helper.load_filament(1).success());
    CHECK(helper.get_slot_info(2).mapped_tool == 2);
}

TEST_CASE_METHOD(UnitsFixture, "ACE refuses an unknown slot naming the chain's real span",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    const auto err = helix::test::apply_edit(helper, 8, helix::SlotInfo{});
    CHECK(err.result == helix::AmsResult::INVALID_SLOT);
    CHECK(err.technical_msg == "Slot 8 out of range (0-7)");
    CHECK(err.suggestion == "Select a valid number (1-8)");
}

TEST_CASE_METHOD(UnitsFixture, "ACE unit status does not end a load sent from here",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    helper.set_running(true);
    REQUIRE(helper.load_filament(1).success());
    REQUIRE(info().action == AmsAction::LOADING);

    const std::string word = GENERATE(as<std::string>{}, "busy", "ready");
    CAPTURE(word);
    send_frame(helper, unit_delta(0, json{{"status", word}}));
    CHECK(info().action == AmsAction::LOADING);

    REQUIRE(helper.pending_ack != nullptr);
    helper.pending_ack();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(info().action == AmsAction::IDLE);
}

TEST_CASE_METHOD(UnitsFixture, "ACE gap in the instance chain takes no commands",
                 "[ams][ace][multiunit][acepro]") {
    start(3, -1, 1, [](json& status) { status.erase("ace_instance_1"); });
    helper.set_running(true);
    auto sys = info();
    REQUIRE(sys.units.size() == 3);
    CHECK(sys.units[1].absent);
    CHECK_FALSE(sys.units[2].absent);
    CHECK(sys.units[2].first_slot_global_index == 8);

    helper.captured_gcodes.clear();
    CHECK_FALSE(helper.start_drying(50.0f, 60, -1, 1).success());
    CHECK_FALSE(helper.stop_drying(1).success());
    REQUIRE(helper.stop_drying(2).success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{"ACE_STOP_DRYING INSTANCE=2"});

    SECTION("a slot action on the gap is refused") {
        AceTestAccess::set_seat(helper, 5, true);
        helper.captured_gcodes.clear();
        CHECK_FALSE(helper.execute_device_action("ace_manual_feed", {}).success());
        CHECK(helper.captured_gcodes.empty());
    }

    SECTION("a filament edit on the gap is refused") {
        SlotInfo edit = helper.get_slot_info(5);
        edit.material = "PLA";
        edit.color_rgb = 0xFF0000;
        helper.captured_gcodes.clear();
        CHECK_FALSE(helix::test::apply_edit(helper, 5, edit).success());
        CHECK(helper.captured_gcodes.empty());
    }

    SECTION("a frame for the missing instance fills the gap") {
        send_frame(helper, unit_delta(1, make_acepro_second_unit_object()));
        REQUIRE(info().units.size() > 1);
        CHECK_FALSE(info().units[1].absent);
        CHECK(helper.stop_drying(1).success());
    }
}

TEST_CASE_METHOD(UnitsFixture, "ACE no first instance feeds the first unit present",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1, 1, [](json& status) { status.erase("ace_instance_0"); });
    REQUIRE_FALSE(info().units.empty());
    REQUIRE(info().units[0].absent);
    helper.captured_gcodes.clear();
    REQUIRE(helper.execute_device_action("ace_manual_feed", {}).success());
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"ACE_FEED INSTANCE=1 INDEX=0 LENGTH=50 SPEED=50"});
}

TEST_CASE_METHOD(UnitsFixture, "ACE unit reporting after the sensors shows them",
                 "[ams][ace][multiunit][acepro]") {
    start(1, -1);
    REQUIRE(info().units.size() == 1);
    send_frame(helper, unit_delta(1, make_acepro_second_unit_object()));
    const auto sys = info();
    REQUIRE(sys.units.size() == 2);
    CHECK(sys.units[1].has_hub_sensor);
    CHECK(sys.units[1].hub_sensor_triggered);
    CHECK(sys.units[1].has_toolhead_sensor);
}

TEST_CASE_METHOD(UnitsFixture, "ACE restart onto fewer units drops the rest",
                 "[ams][ace][multiunit][acepro]") {
    start(3, -1);
    REQUIRE(info().units.size() == 3);
    start(2, -1);
    const auto sys = info();
    REQUIRE(sys.units.size() == 2);
    REQUIRE(sys.total_slots == 8);
    CHECK(sys.tool_to_slot_map.size() <= 8);
    helper.set_running(true);
    CHECK_FALSE(helper.stop_drying(2).success());
}

TEST_CASE_METHOD(UnitsFixture, "ACE load or unload ack keeps a unit's error",
                 "[ams][ace][multiunit][acepro]") {
    start(2, 7);
    helper.set_running(true);

    SECTION("load") {
        REQUIRE(helper.load_filament(4).success());
    }
    SECTION("unload with a tool seated") {
        REQUIRE(helper.unload_filament(7).success());
    }

    send_frame(helper, unit_delta(0, json{{"status", "error"}}));
    REQUIRE(info().action == AmsAction::ERROR);
    REQUIRE(helper.pending_ack != nullptr);
    helper.pending_ack();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(info().action == AmsAction::ERROR);
}

TEST_CASE_METHOD(UnitsFixture, "ACE gap does not take a display number",
                 "[ams][ace][multiunit][acepro]") {
    start(3, -1, 3, [](json& status) { status.erase("ace_instance_1"); });
    const auto sys = info();
    REQUIRE(sys.units.size() == 3);
    CHECK(sys.units[1].absent);
    CHECK(sys.units[0].display_name == "ACE Pro");
    CHECK(sys.units[1].display_name.empty());
    CHECK(sys.units[2].display_name == "ACE Pro #2");
}

TEST_CASE_METHOD(UnitsFixture, "ACE drops a tool number no frame names any more",
                 "[ams][ace][multiunit][acepro]") {
    start(3, -1);
    REQUIRE(helper.get_slot_info(5).mapped_tool == 5);

    SECTION("a restart where an instance goes missing") {
        start(3, 5, 1, [](json& status) { status.erase("ace_instance_1"); });
        const auto sys = info();
        REQUIRE(sys.units.size() == 3);
        CHECK(sys.units[1].absent);
        CHECK(helper.get_slot_info(5).mapped_tool == -1);
        CHECK(sys.current_tool == 5);
        CHECK(sys.current_slot == -1);
        for (int slot = 0; slot < sys.total_slots; ++slot) {
            CHECK(helper.get_slot_info(slot).status != SlotStatus::LOADED);
        }
    }

    SECTION("a frame whose slot names no tool") {
        json slots = second_unit_slots();
        slots[1].erase("tool");
        send_frame(helper, unit_delta(1, json{{"slots", slots}}));
        CHECK(helper.get_slot_info(5).mapped_tool == -1);
        send_frame(helper, manager_delta(json{{"current_index", 5}}));
        CHECK(info().current_slot == -1);
    }
}

TEST_CASE_METHOD(UnitsFixture, "ACE restart onto the REST bridge keeps one unit",
                 "[ams][ace][multiunit][acepro]") {
    start(2, -1);
    REQUIRE(info().units.size() == 2);
    helper.test_on_started();
    REQUIRE_FALSE(client.rpc_calls.empty());
    const auto call = client.rpc_calls.back();
    REQUIRE(call.success_cb);
    REQUIRE(call.error_cb);

    SECTION("the answer carries no slots") {
        json status = json::object();
        status["ace"] = make_acepro_manager_object(-1);
        status["ace_instance_0"] = json{{"status", "ready"}};
        call.success_cb(json{{"result", json{{"status", status}}}});
    }
    SECTION("the query errors") {
        call.error_cb(MoonrakerError{});
    }
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(info().units.size() == 1);

    json slots = make_acepro_slots_array();
    for (auto& slot : slots) {
        slot.erase("tool");
    }
    helper.test_parse_slots_response(json{{"slots", slots}});
    helper.set_running(true);
    helper.captured_gcodes.clear();
    REQUIRE(helper.load_filament(1).success());
    REQUIRE_FALSE(helper.captured_gcodes.empty());
    CHECK(helper.captured_gcodes.back() == "ACE_CHANGE_TOOL TOOL=1");
    helper.stop();
}

TEST_CASE("ACE judges a tool on the slot the driver numbers it",
          "[ams][ace][multiunit][acepro][filament_mapping][preflight]") {
    helix::test::RegisteredBackend<AmsBackendAceTestHelper> reg;
    AmsBackendAceTestHelper& backend = *reg;
    json slots = make_acepro_slots_array();
    slots[0]["tool"] = 2;
    slots[2]["tool"] = 0;
    slots[2]["status"] = "empty";
    send_frame(backend, unit_delta(0, json{{"slots", slots}}));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(backend.firmware_default_routing().head(0) == 2);
    CHECK(backend.firmware_default_routing().head(2) == 0);

    helix::GcodeToolInfo t0{};
    t0.tool_index = 0;
    t0.color_known = false;
    auto& ams = helix::AmsState::instance();
    const auto available = ams.collect_available_slots();
    const auto seed = ams.seed_tool_mappings({t0}, available);
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].mapped_slot == 2);

    const auto* printing = helix::FilamentMapper::resolve_printing_slot(
        seed[0], available, ams.collect_firmware_routing());
    REQUIRE(printing != nullptr);
    CHECK(printing->slot_index == 2);
    CHECK(helix::chip_severity(t0, printing) == helix::ChipSeverity::Block);

    const auto preflight = helix::file_preflight({t0}, seed, false);
    REQUIRE(preflight.checks.size() == 1);
    CHECK(preflight.checks[0].severity == helix::ToolCheck::Severity::EmptySlot);
    CHECK(preflight.has_block());
}
