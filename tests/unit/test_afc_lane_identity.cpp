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

#include "../test_helpers/afc_test_fixtures.h"
#include "ams_backend_afc.h"
#include "ams_types.h"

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
