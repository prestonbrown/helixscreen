// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_lane_identity.cpp
 * @brief AFC state that belongs to a lane follows that lane by name.
 *
 * The current lane is held as a slot index, and the units reorder by lowest
 * lane number once they arrive, so the index must be re-resolved by name.
 * Toolhead sensors belong to one extruder each, so the current lane's path is
 * judged by the sensors of the extruder it feeds.
 */

#include "../test_helpers/afc_lane_feed.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "ams_backend_afc.h"
#include "ams_types.h"
#include "display_numbering.h"
#include "printer_discovery.h"
#include "tool_state.h"

#include "../catch_amalgamated.hpp"

// A lane that sorts ahead of the ones discovered first moves every slot index
// when the units arrive. The boot query answers in one frame, so the current
// lane is resolved before that reorder; it and the next lane must follow by name.
TEST_CASE("AFC current and next lane survive the unit reorder by name",
          "[ams][afc][mixed][reconciliation]") {
    AmsBackendAfcTestHelper helper;
    AfcTestAccess::initialize_slots(helper,
                                    std::vector<std::string>{"lane1", "lane2", "lane3", "e0"});
    helper.feed_afc_state({{"units", {"Box_Turtle Turtle_1", "Box_Turtle Tools"}},
                           {"lanes", {"lane1", "lane2", "lane3", "e0"}},
                           {"extruders", {"extruder"}}});

    auto unit = [](const nlohmann::json& lanes) {
        return nlohmann::json{
            {"lanes", lanes}, {"extruders", {"extruder"}}, {"hubs", {}}, {"buffers", {}}};
    };
    helper.feed_status_update({{"AFC", {{"current_load", "lane2"}, {"next_lane", "lane3"}}},
                               {"AFC_BoxTurtle Turtle_1", unit({"lane1", "lane2", "lane3"})},
                               {"AFC_BoxTurtle Tools", unit({"e0"})}});

    const auto& slots = AfcTestAccess::slots(helper);
    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(slots.name_of(0) == "e0");
    CHECK(slots.name_of(info.current_slot) == "lane2");
    CHECK(slots.name_of(info.next_slot) == "lane3");
}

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

namespace {
/// Seeds and reads the slot indices system_info_ holds, which no frame sets directly.
struct SlotIndexHelper : AmsBackendAfcTestHelper {
    void seed(int current, int pending, int working) {
        system_info_.current_slot = current;
        system_info_.pending_target_slot = pending;
        system_info_.operation_working_slot = working;
    }
    [[nodiscard]] const AmsSystemInfo& held() const {
        return system_info_;
    }
};

nlohmann::json unit_object(const nlohmann::json& lanes) {
    return {{"lanes", lanes}, {"extruders", {"extruder"}}, {"hubs", {}}, {"buffers", {}}};
}
} // namespace

// Every slot index follows its lane across the reorder, and one whose lane is gone
// names nothing rather than whichever lane took its place.
TEST_CASE("AFC pending and working slots follow their lanes; a vanished lane's index clears",
          "[ams][afc][mixed][reconciliation]") {
    SlotIndexHelper helper;
    AfcTestAccess::initialize_slots(
        helper, std::vector<std::string>{"lane1", "lane2", "lane3", "e0", "ghost"});
    helper.feed_afc_state({{"units", {"Box_Turtle Turtle_1", "Box_Turtle Tools"}},
                           {"lanes", {"lane1", "lane2", "lane3", "e0"}},
                           {"extruders", {"extruder"}}});
    helper.seed(/*current=*/4, /*pending=*/1, /*working=*/2);

    helper.feed_status_update({{"AFC_BoxTurtle Turtle_1", unit_object({"lane1", "lane2", "lane3"})},
                               {"AFC_BoxTurtle Tools", unit_object({"e0"})}});

    const auto& slots = AfcTestAccess::slots(helper);
    REQUIRE(slots.name_of(0) == "e0");
    CHECK(slots.name_of(helper.held().pending_target_slot) == "lane2");
    CHECK(slots.name_of(helper.held().operation_working_slot) == "lane3");
    CHECK(helper.held().current_slot == -1);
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

// Each lane feeds the head its extruder drives, so the unit view badges a lane on
// extruder2 E2 rather than the first lane's head.
TEST_CASE_METHOD(LVGLTestFixture, "AFC lanes badge the head their own extruder drives",
                 "[ams][afc][multi_extruder][heads]") {
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"AFC", "AFC_extruder extruder", "AFC_extruder extruder1", "AFC_extruder extruder2",
         "AFC_stepper lane1", "AFC_stepper lane2", "AFC_stepper lane3", "extruder", "extruder1",
         "extruder2", "heater_bed", "gcode_move"}));
    auto& tools = helix::ToolState::instance();
    tools.deinit_subjects();
    tools.init_subjects(false);
    tools.init_tools(hw);

    AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes(3);
    helper.feed_afc_state({{"extruders", {"extruder", "extruder1", "extruder2"}}});
    helper.feed_afc_stepper("lane1", {{"extruder", "extruder"}});
    helper.feed_afc_stepper("lane2", {{"extruder", "extruder1"}});
    helper.feed_afc_stepper("lane3", {{"extruder", "extruder2"}});

    CHECK(helper.filament_head_count() == 3);
    // The badge is the one the overview gives that extruder by name.
    const auto info = helper.get_system_info();
    const char* extruders[] = {"extruder", "extruder1", "extruder2"};
    std::vector<std::string> badges;
    for (int slot = 0; slot < 3; ++slot) {
        CAPTURE(slot);
        CHECK(helper.head_for_slot(slot) == slot);
        badges.push_back(helix::ui::active_slot_head_badge_label(helper, info, slot));
        CHECK(badges.back() == helix::ui::active_extruder_head_badge_label(extruders[slot]));
    }
    CHECK(badges[0] != badges[1]);
    CHECK(badges[1] != badges[2]);

    tools.deinit_subjects();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}
