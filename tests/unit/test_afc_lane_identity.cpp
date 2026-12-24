// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief AFC state that belongs to a lane follows that lane by name.
 *
 * The current lane is held as a slot index, and the units reorder by lowest
 * lane number once they arrive, so the index must be re-resolved by name.
 * Toolhead sensors belong to one extruder each, so the current lane's path is
 * judged by the sensors of the extruder it feeds.
 */

#include "ui_batch_filament_modal.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/afc_lane_feed.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "afc_status_parse.h"
#include "ams_backend_afc.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_action_set.h"
#include "filament_op_execute.h"
#include "printer_discovery.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/registered_backend.h"
#include "tool_state.h"

#include <fstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

nlohmann::json unit_object(const nlohmann::json& lanes) {
    return {{"lanes", lanes}, {"extruders", {"extruder"}}, {"hubs", {}}, {"buffers", {}}};
}
} // namespace

// Each extruder publishes its own tool_start; the last one parsed must not
// decide how far the current lane's filament reaches.
TEST_CASE("AFC current lane path follows its own extruder's toolhead sensor",
          "[ams][afc][multi_extruder][path]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes(2);
    helper.feed_afc_state({{"extruders", {"extruder", "extruder1"}}});
    helper.feed_afc_stepper("lane1", {{"extruder", "extruder"}, {"prep", true}, {"load", true}});
    helper.feed_afc_stepper("lane2", {{"extruder", "extruder1"}, {"prep", true}, {"load", true}});

    SECTION("its extruder tripped, another parsed after it clear") {
        helper.feed_afc_extruder("extruder", {{"tool_start_status", true}});
        helper.feed_afc_extruder("extruder1", {{"tool_start_status", false}});
        helper.feed_afc_state({{"current_load", "lane1"}});
        CHECK(helper.get_filament_segment() == PathSegment::TOOLHEAD);
    }
    SECTION("its extruder clear, another parsed after it tripped") {
        helper.feed_afc_extruder("extruder1", {{"tool_start_status", false}});
        helper.feed_afc_extruder("extruder", {{"tool_start_status", true}});
        helper.feed_afc_state({{"current_load", "lane2"}});
        CHECK(helper.get_filament_segment() == PathSegment::LANE);
    }
}

// Two heads, the lane's own clear and another loaded, the loaded one parsed
// last. Each decision reads the head it is about, not the last frame.
TEST_CASE("AFC toolhead decisions read the head they are about",
          "[ams][afc][multi_extruder][recovery]") {
    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(2);
    helper.set_running(true);
    helper.feed_afc_state({{"extruders", {"extruder", "extruder1"}}});
    helper.feed_afc_stepper("lane1", {{"extruder", "extruder"}});
    helper.feed_afc_stepper("lane2", {{"extruder", "extruder1"}});

    SECTION("recovery for a lane at an empty head ejects it rather than unloading") {
        helper.feed_afc_extruder("extruder", {{"tool_start_status", false}});
        helper.feed_afc_extruder("extruder1", {{"tool_start_status", true}});
        helper.set_current_lane("lane1");
        helper.feed_afc_state({{"error_state", true},
                               {"current_state", "Error"},
                               {"message", {{"message", "Lane 1 jammed"}, {"type", "error"}}}});

        const auto event = helper.current_error();
        REQUIRE(event.has_value());
        std::vector<std::string> gcodes;
        for (const auto& action : event->recovery_actions)
            gcodes.push_back(action.gcode);
        CHECK(std::find(gcodes.begin(), gcodes.end(), "LANE_UNLOAD LANE=lane1") != gcodes.end());
        CHECK(std::find(gcodes.begin(), gcodes.end(), "TOOL_UNLOAD") == gcodes.end());
    }
    SECTION("a lane reset is refused while any head holds filament") {
        helper.set_lane_hub_routing("lane1", "Turtle_1");
        helper.set_hub_sensor("Turtle_1", true);
        helper.set_active_load_lane("lane1");
        helper.set_lane_load_sensor(0, true);
        REQUIRE(helper.can_recover_lane_position(0));

        // Another head holds filament; lane1's own head, parsed last, is clear.
        helper.feed_afc_extruder("extruder1", {{"tool_start_status", true}});
        helper.feed_afc_extruder("extruder", {{"tool_start_status", false}});
        CHECK_FALSE(helper.can_recover_lane_position(0));
    }
    SECTION("a lane naming a head that has not reported is not judged by the carriage's") {
        helper.feed_status_update({{"toolchanger", {{"tool_number", 0}, {"status", "ready"}}}});
        REQUIRE(helper.get_system_info().mount_state == MountState::MOUNTED);
        helper.feed_afc_stepper("lane2", {{"prep", true}, {"load", true}});
        helper.feed_afc_extruder("extruder", {{"tool_start_status", true}});
        helper.set_current_lane("lane2");
        CHECK(helper.get_filament_segment() == PathSegment::LANE);
    }
}

// A tool mapping AFC asserted before the reorder still resolves lane_data keyed
// by that tool once its lane has moved.
TEST_CASE("AFC T-keyed lane_data reaches its lane after the unit reorder",
          "[ams][afc][lane_data][reconciliation]") {
    AmsBackendAfcTestHelper helper;
    AfcTestAccess::initialize_slots(helper, std::vector<std::string>{"lane1", "lane2", "e0"});
    helper.feed_afc_state({{"units", {"Box_Turtle Turtle_1", "Box_Turtle Tools"}},
                           {"lanes", {"lane1", "lane2", "e0"}},
                           {"extruders", {"extruder"}}});
    helix::test::feed_lane_status(helper, "lane1", {{"map", "T0"}});
    helix::test::feed_lane_status(helper, "e0", {{"map", "T1"}});

    helper.feed_status_update({{"AFC_BoxTurtle Turtle_1", unit_object({"lane1", "lane2"})},
                               {"AFC_BoxTurtle Tools", unit_object({"e0"})}});
    const int lane1 = AfcTestAccess::slots(helper).index_of("lane1");
    REQUIRE(lane1 == 1);

    helix::test::feed_lane_data(helper, {{"T0", {{"color", "#FF0000"}, {"material", "PLA"}}}});
    CHECK(helper.get_slot_info(lane1).color_rgb == 0xFF0000);
}

// Heads run in Klipper extruder order whatever order AFC lists its extruders in, and an
// AFC_extruder section named apart from its extruder sorts by the extruder. On a real
// printer the configfile answer usually lands after the first frame.
TEST_CASE("AFC heads follow Klipper extruder order, not AFC's list or section names",
          "[ams][afc][multi_extruder][heads]") {
    const auto topology = AmsBackendAfc::parse_configfile_topology(
        {{"result",
          {{"status",
            {{"configfile",
              {{"settings",
                {{"afc_extruder e0", {{"extruder_name", "extruder2"}}},
                 {"afc_extruder e1", {{"extruder_name", "extruder"}}},
                 {"afc_extruder e2", {{"extruder_name", "extruder1"}}}}}}}}}}}});
    for (const bool config_first : {true, false}) {
        CAPTURE(config_first);
        AmsBackendAfcTestHelper helper;
        if (config_first) {
            AfcTestAccess::apply_configfile_topology(helper, topology);
        }
        helper.initialize_test_lanes(3);
        helper.feed_afc_state({{"extruders", {"e1", "e0", "e2"}}});
        helper.feed_afc_stepper("lane1", {{"extruder", "e0"}});
        helper.feed_afc_stepper("lane2", {{"extruder", "e1"}});
        helper.feed_afc_stepper("lane3", {{"extruder", "e2"}});
        if (!config_first) {
            AfcTestAccess::apply_configfile_topology(helper, topology);
        }

        REQUIRE(helper.filament_head_count() == 3);
        CHECK(helper.head_for_slot(0) == 2); // e0 drives extruder2
        CHECK(helper.head_for_slot(1) == 0); // e1 drives extruder
        CHECK(helper.head_for_slot(2) == 1); // e2 drives extruder1
    }
}

namespace {
/// Two heads: extruder fed from a hub by lane1 and lane2, lane2 seated in it;
/// extruder1 fed directly by lane3 alone.
void stage_two_heads(AmsBackendAfcTestHelper& helper) {
    helper.initialize_test_lanes_with_slots(3);
    helper.set_running(true);
    helper.feed_afc_state({{"extruders", {"extruder", "extruder1"}}});
    helper.feed_afc_stepper("lane1", {{"extruder", "extruder"}, {"prep", true}, {"load", true}});
    helper.feed_afc_stepper("lane2", {{"extruder", "extruder"}, {"prep", true}, {"load", true}});
    helper.feed_afc_stepper("lane3", {{"extruder", "extruder1"}, {"prep", true}, {"load", true}});
    helper.feed_afc_extruder("extruder", {{"lane_loaded", "lane2"}, {"tool_start_status", true}});
    helper.feed_afc_extruder("extruder1", {{"lane_loaded", nullptr}});
}
} // namespace

// The pickers load and unload each head through its own lane: the one seated in
// it, else the only lane that feeds it.
TEST_CASE("AFC head pickers act on each head's own lane", "[ams][afc][multi_extruder][heads]") {
    AmsBackendAfcTestHelper helper;
    stage_two_heads(helper);
    const auto view = helix::ui::read_filament_head_view(&helper, get_printer_state());
    REQUIRE(view.heads.size() == 2);

    const auto load = helix::ui::decide_head_picker_rows(view, helix::ui::HeadPickOp::Load);
    const auto unload = helix::ui::decide_head_picker_rows(view, helix::ui::HeadPickOp::Unload);
    REQUIRE(load.size() == 2);
    REQUIRE(unload.size() == 2);
    CHECK(load[0].slot == 1); // lane2, seated in extruder
    CHECK(load[1].slot == 2); // lane3, extruder1's only lane
    CHECK(unload[0].slot == 1);
    CHECK(unload[0].enabled);
    CHECK(unload[1].slot == 2);
}

// A head several lanes feed with none seated names no lane of its own: loading it
// is a per-lane choice, and nothing is seated to unload.
TEST_CASE("AFC head fed by several lanes with none seated names no lane",
          "[ams][afc][multi_extruder][heads]") {
    AmsBackendAfcTestHelper helper;
    stage_two_heads(helper);
    helper.feed_afc_extruder("extruder", {{"lane_loaded", nullptr}, {"tool_start_status", false}});
    const auto view = helix::ui::read_filament_head_view(&helper, get_printer_state());
    REQUIRE(view.heads.size() == 2);
    CHECK_FALSE(view.heads[0].source_slot.has_value());
    CHECK(view.heads[0].source_gap == helix::ui::SourceGap::SeveralLanes);
    REQUIRE(view.heads[0].lane_options.size() == 2);
    CHECK(view.heads[0].lane_options[0].slot == 0);
    CHECK(view.heads[0].lane_options[1].slot == 1);
    CHECK_FALSE(view.heads[0].unload_slot.has_value());
    CHECK(view.heads[1].source_slot == 2);
}

// A head nothing is seated in has nothing to unload where its toolhead sensor, reported
// fitted by AFC itself, reads clear, or where its only lane is empty. tool_start "buffer"
// borrows the buffer's switch and registers no toolhead sensor, so its status says nothing.
TEST_CASE("AFC head with nothing seated is no Unload target unless nothing can tell",
          "[ams][afc][multi_extruder][heads]") {
    struct Row {
        const char* name;
        const char* tool_start; ///< nullptr: not published
        bool sensor;
        bool lane_empty;
        bool reads_empty;
    };
    const Row rows[] = {
        {"fitted sensor reads clear", "sht36:PA1", false, false, true},
        {"only lane empty, whatever the sensor reads", nullptr, true, true, true},
        {"tool_start is the buffer", "buffer", false, false, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        AmsBackendAfcTestHelper helper;
        stage_two_heads(helper);
        if (row.lane_empty) {
            helper.feed_afc_stepper("lane3", {{"prep", false}, {"load", false}});
        }
        nlohmann::json head = {{"tool_start_status", row.sensor}};
        if (row.tool_start) {
            head["tool_start"] = row.tool_start;
        }
        helper.feed_afc_extruder("extruder1", head);

        CHECK((helper.head_has_filament(1) == std::optional<bool>(false)) == row.reads_empty);
        if (row.reads_empty) {
            const auto view = helix::ui::read_filament_head_view(&helper, get_printer_state());
            const auto unload =
                helix::ui::decide_head_picker_rows(view, helix::ui::HeadPickOp::Unload);
            REQUIRE(unload.size() == 2);
            CHECK(unload[0].enabled); // lane2 seated in extruder
            CHECK_FALSE(unload[1].enabled);
        }
    }
}

using namespace helix;

namespace helix {

class AfcTagHelper : public AmsBackendAfc {
  public:
    explicit AfcTagHelper(const std::vector<std::string>& names) : AmsBackendAfc(nullptr, nullptr) {
        // The unit objects build the slots from the discovered lanes.
        set_discovered_lanes(names, {});
    }

    void feed(const nlohmann::json& params) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({params, 0.0});
        handle_status_update(notification);
    }
};

} // namespace helix

namespace {

nlohmann::json ace_slot(int index, int rfid, const char* material, std::vector<int> rgb) {
    return {{"index", index},       {"status", "ready"}, {"rfid", rfid}, {"sku", ""},
            {"material", material}, {"uid", ""},         {"color", rgb}};
}

} // namespace

TEST_CASE("AFC unit object: ACE slot and CFS lane tags parse", "[afc][afc_tags]") {
    const auto ace = afc::parse_unit_object(
        {{"ace_slots", {ace_slot(1, 2, "PETG", {255, 0, 0}), ace_slot(0, 1, "PLA", {0, 0, 0})}}});
    REQUIRE(ace.ace.has_value());
    REQUIRE(ace.ace->slot_tags.has_value());
    REQUIRE(ace.ace->slot_tags->size() == 2);
    // Slot 0's read found no tag; slot 1's identified a red PETG.
    CHECK_FALSE((*ace.ace->slot_tags)[0].has_value());
    REQUIRE((*ace.ace->slot_tags)[1].has_value());
    CHECK((*ace.ace->slot_tags)[1]->material == std::optional<std::string>("PETG"));
    CHECK((*ace.ace->slot_tags)[1]->color_rgb == std::optional<uint32_t>(0xFF0000));

    const auto cfs = afc::parse_unit_object(
        {{"cfs",
          {{"online", true},
           {"lanes",
            {{"lane1",
              {{"slot", "A"},
               {"tag",
                {{"material", "PLA"}, {"color", "00FF00"}, {"weight", 1000}, {"spool_id", 12}}}}},
             {"lane2", {{"slot", "B"}, {"tag", nullptr}}}}}}}});
    REQUIRE(cfs.cfs_lane_tags.has_value());
    const auto& lane1 = cfs.cfs_lane_tags->at("lane1");
    REQUIRE(lane1.has_value());
    CHECK(lane1->material == std::optional<std::string>("PLA"));
    CHECK(lane1->color_rgb == std::optional<uint32_t>(0x00FF00));
    CHECK(lane1->total_weight_g == std::optional<float>(1000.0f));
    CHECK(lane1->spoolman_id == std::optional<int>(12));
    CHECK_FALSE(cfs.cfs_lane_tags->at("lane2").has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC ACE unit: a lane's tag is its slot's RFID read",
                 "[afc][afc_tags][ams]") {
    helix::test::RegisteredBackend<AfcTagHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcTagHelper& afc = *reg;
    // lane1 draws from ACE slot 2, lane2 from slot 1 (each lane's `lane` index).
    afc.feed({{"AFC", {{"units", {"ACE Ace_1"}}}},
              {"AFC_ACE Ace_1",
               {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
                {"extruders", {"extruder"}},
                {"hubs", {"Ace_1"}},
                {"buffers", nlohmann::json::array()},
                {"ace_dryer", "stop"},
                {"ace_slots",
                 {ace_slot(0, 2, "PLA", {0, 0, 255}), ace_slot(1, 2, "ABS", {255, 255, 255}),
                  ace_slot(2, 3, "", {0, 0, 0}), ace_slot(3, 0, "", {0, 0, 0})}}}}});
    afc.feed({{"AFC_lane lane1", {{"lane", 2}}},
              {"AFC_lane lane2", {{"lane", 1}}},
              {"AFC_lane lane3", {{"lane", 3}}},
              {"AFC_lane lane4", {{"lane", 4}}}});

    // One unit: its lanes fill slots 0-3 in the unit's order.
    const auto tag1 = afc.tag_reading(0);
    REQUIRE(tag1.has_value());
    CHECK(tag1->material == std::optional<std::string>("ABS"));
    CHECK(tag1->color_rgb == std::optional<uint32_t>(0xFFFFFF));
    const auto tag2 = afc.tag_reading(1);
    REQUIRE(tag2.has_value());
    CHECK(tag2->material == std::optional<std::string>("PLA"));
    // A read still in progress is no reading.
    CHECK_FALSE(afc.tag_reading(2).has_value());
}

TEST_CASE_METHOD(LVGLTestFixture, "AFC CFS unit: a lane's tag comes from cfs.lanes",
                 "[afc][afc_tags][ams]") {
    helix::test::RegisteredBackend<AfcTagHelper> reg{
        std::vector<std::string>{"lane1", "lane2", "lane3", "lane4"}};
    AfcTagHelper& afc = *reg;
    const auto frame = [](const nlohmann::json& lane1_tag) {
        return nlohmann::json{
            {"AFC", {{"units", {"CFS cfs_1"}}}},
            {"AFC_CFS cfs_1",
             {{"lanes", {"lane1", "lane2", "lane3", "lane4"}},
              {"extruders", {"extruder"}},
              {"hubs", {"cfs_1"}},
              {"buffers", nlohmann::json::array()},
              {"cfs", {{"lanes", {{"lane1", {{"slot", "A"}, {"tag", lane1_tag}}}}}}}}}};
    };
    afc.feed(frame({{"material", "PETG"}, {"color", "112233"}, {"weight", 500}}));

    auto tag = afc.tag_reading(0);
    REQUIRE(tag.has_value());
    CHECK(tag->material == std::optional<std::string>("PETG"));
    CHECK(tag->color_rgb == std::optional<uint32_t>(0x112233));
    CHECK(tag->total_weight_g == std::optional<float>(500.0f));

    // The next read found no tag: the lane has no reading any more.
    afc.feed(frame(nullptr));
    CHECK_FALSE(afc.tag_reading(0).has_value());
}

// A remapped tool keeps the lane_data record of the lane it LEFT off the lane it joined.
//
// Capture: AFC 1.3.1 with virtual tools (multiple_tool_mapping) on a Box Turtle "Turtle 1"
// plus a toolchanger lane `e1`, six units, 23 lanes. AFC keys its lane_data namespace by
// T(n), one record per mapped tool, so the record under "T0" describes whichever lane held
// T0 when AFC wrote it. Lanes that map several tools leave keys no tracked lane claims
// (T20, T9, T21), and those keep the payload parked for replay.
//
// At boot T0 sat on `e1` (Watts Kraken Black CF, ASA-CF, spool 29). At print start AFC
// moved T0 to Turtle 1's lane2 (West3D Supernova Black, ASA, spool 70). The lane2 card,
// its label and the mounted-tool card all read ASA-CF / spool 29 from then on.

namespace {

nlohmann::json load_capture() {
    const std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string dir =
        pos != std::string::npos ? src.substr(0, pos) + "/tests/fixtures/" : "tests/fixtures/";
    const std::string path = dir + "afc_boxturtle_toolchanger_multimap.json";
    std::ifstream f(path);
    INFO("fixture missing or unreadable: " << path);
    REQUIRE(f.is_open());
    nlohmann::json j;
    f >> j;
    return j;
}

class AfcCaptureHelper : public AmsBackendAfc {
  public:
    AfcCaptureHelper() : AmsBackendAfc(nullptr, nullptr) {}
    // The frames queue main-thread work, which must run while the backend is alive.
    ~AfcCaptureHelper() override {
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const nlohmann::json& status) {
        nlohmann::json notification;
        notification["params"] = nlohmann::json::array({status, 0.0});
        handle_status_update(notification);
    }

    void lane_data(const nlohmann::json& value) {
        nlohmann::json response;
        response["result"]["namespace"] = "lane_data";
        response["result"]["value"] = value;
        REQUIRE(AfcTestAccess::apply_lane_data_response(*this, response));
    }
};

const SlotInfo* unit_slot(const AmsSystemInfo& info, const std::string& unit_name, int index) {
    for (const auto& unit : info.units) {
        if (unit.name == unit_name && index < unit.slot_count)
            return info.get_slot_global(unit.first_slot_global_index + index);
    }
    return nullptr;
}

/// The capture as it stood at boot, before AFC moved T0 from e1 to lane2: lane2 maps
/// T2 and T20 (the backend's own boot log says so), e1 holds T0, and lane_data's T0
/// record is e1's.
struct BootState {
    nlohmann::json status;
    nlohmann::json lane_data;
};

BootState boot_state(const nlohmann::json& cap) {
    BootState boot{cap["status"], cap["lane_data"]};
    boot.status["AFC_stepper lane2"]["map"] = {"T2", "T20"};
    boot.status["AFC_stepper lane2"]["current_map"] = "T2";
    boot.status["AFC_lane e1"]["map"] = {"T0"};
    boot.status["AFC_lane e1"]["current_map"] = "T0";

    const auto& e1 = cap["status"]["AFC_lane e1"];
    auto& t0 = boot.lane_data["T0"];
    t0["material"] = e1["material"];
    t0["vendor_name"] = e1["spool_vendor"];
    t0["name"] = e1["filament_name"];
    t0["color"] = e1["color"];
    t0["colors"] = nlohmann::json::array({e1["color"]});
    t0["spool_id"] = e1["spool_id"];
    t0["weight"] = e1["weight"];
    return boot;
}

/// The print-start remap: only the two lanes whose maps changed, as a delta.
nlohmann::json remap_delta() {
    nlohmann::json delta;
    delta["AFC_stepper lane2"]["map"] = {"T2", "T20", "T0"};
    delta["AFC_stepper lane2"]["current_map"] = "T0";
    delta["AFC_lane e1"]["map"] = nlohmann::json::array();
    delta["AFC_lane e1"]["current_map"] = "";
    return delta;
}

} // namespace

TEST_CASE_METHOD(
    LVGLTestFixture,
    "AFC virtual tools: a tool moving lanes does not carry its old lane's lane_data along",
    "[ams][afc][lane_data][virtual_tools]") {
    const auto cap = load_capture();
    const auto boot = boot_state(cap);

    PrinterDiscovery discovery;
    discovery.parse_objects(cap["object_list"]);
    helix::test::RegisteredBackend<AfcCaptureHelper> reg;
    AfcCaptureHelper& afc = *reg;
    afc.set_discovery(discovery);
    // start() builds the registry from discovery before the subscription's first frame.
    AfcTestAccess::initialize_slots(afc, discovery.afc_lane_names());

    // The DB query and the subscription race at startup; either may land first.
    SECTION("lane_data answered before the first status frame") {
        afc.lane_data(boot.lane_data);
        afc.feed(boot.status);
    }
    SECTION("lane_data answered after the first status frame") {
        afc.feed(boot.status);
        afc.lane_data(boot.lane_data);
    }

    const AmsSystemInfo at_boot = afc.get_system_info();
    const SlotInfo* booted = unit_slot(at_boot, "Box_Turtle Turtle_1", 1);
    REQUIRE(booted != nullptr);
    REQUIRE(booted->spoolman_id == 70); // precondition: boot state reads right
    // Every tool the lane maps reaches the slot, in AFC's order; the one in use is still
    // mapped_tool.
    CHECK(booted->mapped_tool == 2);
    CHECK(booted->lane_tools == std::vector<int>{2, 20});

    afc.feed(remap_delta());

    const AmsSystemInfo info = afc.get_system_info();

    // Turtle 1 as AFC reports it in the capture, lane by lane.
    struct Expect {
        const char* material;
        int spool;
        int tool;
    };
    const Expect turtle[] = {{"ASA", 73, 16}, {"ASA", 70, 0}, {"PLA", 12, 4}, {"", 0, 10}};
    for (int i = 0; i < 4; ++i) {
        const SlotInfo* slot = unit_slot(info, "Box_Turtle Turtle_1", i);
        REQUIRE(slot != nullptr);
        INFO("Turtle 1 lane index " << i);
        CHECK(slot->material == turtle[i].material);
        CHECK(slot->spoolman_id == turtle[i].spool);
        CHECK(slot->mapped_tool == turtle[i].tool);
    }

    const SlotInfo* lane2 = unit_slot(info, "Box_Turtle Turtle_1", 1);
    REQUIRE(lane2 != nullptr);
    CHECK(lane2->lane_tools == std::vector<int>{2, 20, 0});
    CHECK(unit_slot(info, "Box_Turtle Turtle_1", 0)->lane_tools.empty());

    const SlotInfo* e1 = unit_slot(info, "Toolchanger Tools", 0);
    REQUIRE(e1 != nullptr);
    CHECK(e1->material == "ASA-CF");
    CHECK(e1->spoolman_id == 29);

    // A map-only change (AFC_ADD_MAPPING, then AFC_REMOVE_MAPPING) reaches the slots version
    // the tool badges follow; a frame that changes nothing does not.
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(false);
    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();
    const auto version = [&] { return lv_subject_get_int(ams.get_slots_version_subject()); };
    const auto lane2_tools = [&] {
        return unit_slot(afc.get_system_info(), "Box_Turtle Turtle_1", 1)->lane_tools;
    };
    const auto lane2_map = [&](std::initializer_list<const char*> tools) {
        nlohmann::json delta;
        delta["AFC_stepper lane2"]["map"] = tools;
        afc.feed(delta);
        ams.sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
    };
    int seen = version();
    lane2_map({"T2", "T20", "T0", "T7"});
    CHECK(version() > seen);
    CHECK(lane2_tools() == std::vector<int>{2, 20, 0, 7});
    seen = version();
    lane2_map({"T2", "T20", "T0"});
    CHECK(version() > seen);
    CHECK(lane2_tools() == std::vector<int>{2, 20, 0});
    seen = version();
    lane2_map({"T2", "T20", "T0"});
    CHECK(version() == seen);
    ams.deinit_subjects();
}
