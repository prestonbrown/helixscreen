// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_afc.h"
#include "test_helpers/afc_test_fixtures.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("AFC single-unit: the hub sensor sets the unit's flag and the OUTPUT segment",
          "[ams][hub_sensor][afc]") {
    helix::AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(4);
    helper.set_discovered_lanes({"lane1", "lane2", "lane3", "lane4"}, {"Turtle_1"});
    helper.setup_multi_unit({{"Turtle_1", {"lane1", "lane2", "lane3", "lane4"}}});

    helper.feed_afc_hub("Turtle_1", {{"state", true}});
    const auto& info = helper.get_system_info_mutable();
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].has_hub_sensor);
    CHECK(info.units[0].hub_sensor_triggered);
    CHECK(helper.test_compute_filament_segment() == helix::PathSegment::OUTPUT);

    helper.feed_afc_hub("Turtle_1", {{"state", false}});
    CHECK_FALSE(helper.get_system_info_mutable().units[0].hub_sensor_triggered);
}

TEST_CASE("AFC multi-unit: each hub reaches its own unit and any hub gives OUTPUT",
          "[ams][hub_sensor][afc]") {
    helix::AmsBackendAfcTestHelper helper;
    helper.initialize_test_lanes_with_slots(8);
    helper.set_discovered_lanes(
        {"lane1", "lane2", "lane3", "lane4", "lane5", "lane6", "lane7", "lane8"},
        {"Turtle_1", "Turtle_2"});
    // A state known before the reorganize reaches the unit it names.
    helper.set_hub_sensor("Turtle_1", true);
    helper.set_hub_sensor("Turtle_2", false);
    helper.setup_multi_unit({{"Turtle_1", {"lane1", "lane2", "lane3", "lane4"}},
                             {"Turtle_2", {"lane5", "lane6", "lane7", "lane8"}}});

    auto check_units = [&](bool first, bool second) {
        const auto& info = helper.get_system_info_mutable();
        REQUIRE(info.units.size() == 2);
        CHECK(info.units[0].name == "Turtle_1");
        CHECK(info.units[1].name == "Turtle_2");
        CHECK(info.units[0].has_hub_sensor);
        CHECK(info.units[1].has_hub_sensor);
        CHECK(info.units[0].hub_sensor_triggered == first);
        CHECK(info.units[1].hub_sensor_triggered == second);
    };
    check_units(true, false);

    helper.feed_afc_hub("Turtle_1", {{"state", false}});
    helper.feed_afc_hub("Turtle_2", {{"state", true}});
    check_units(false, true);
    CHECK(helper.test_compute_filament_segment() == helix::PathSegment::OUTPUT);

    helper.feed_afc_hub("Turtle_2", {{"state", false}});
    check_units(false, false);
    CHECK(helper.test_compute_filament_segment() == helix::PathSegment::NONE);
}
