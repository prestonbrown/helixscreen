// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// AFC's path sensors: each lane's prep and load, each unit's hub, each head's tool_start and
// tool_end, with no expectation (AFC's position is read from these sensors) and no toggle.

#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/afc_test_fixtures.h"
#include "ams_backend_afc.h"
#include "ams_path_sensors.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AfcTestAccess;
using helix::AmsBackendAfcTestHelper;
using helix::PathSensor;
using helix::PathSensorPlace;
using helix::PathSensorState;

namespace {

const PathSensor* sensor_with_id(const std::vector<PathSensor>& all, const std::string& id) {
    const auto it =
        std::find_if(all.begin(), all.end(), [&](const PathSensor& s) { return s.id == id; });
    return it == all.end() ? nullptr : &*it;
}

} // namespace

TEST_CASE("AFC publishes its lane, hub and toolhead sensors read-only",
          "[ams][afc][path-sensors]") {
    AmsBackendAfcTestHelper b;
    b.initialize_test_lanes_with_slots(2);
    b.set_lane_prep_sensor(0, true);
    b.set_lane_load_sensor(0, true);
    b.set_lane_prep_sensor(1, false);
    b.set_lane_load_sensor(1, false);
    auto& head = AfcTestAccess::extruder_sensors(b)["extruder"];
    head.start_sensor_fitted = true;
    head.end_sensor_fitted = false;
    head.tool_start = true;

    const auto all = b.path_sensors();
    REQUIRE(sensor_with_id(all, "lane1_prep"));
    CHECK(sensor_with_id(all, "lane1_prep")->place == PathSensorPlace::LaneEntry);
    CHECK(sensor_with_id(all, "lane1_load")->state == PathSensorState::Triggered);
    CHECK(sensor_with_id(all, "lane2_load")->state == PathSensorState::Empty);
    CHECK(sensor_with_id(all, "lane2_load")->slot == 1);
    REQUIRE(sensor_with_id(all, "extruder_tool_start"));
    CHECK(sensor_with_id(all, "extruder_tool_start")->state == PathSensorState::Triggered);
    CHECK(sensor_with_id(all, "extruder_tool_start")->shared_route);
    CHECK_FALSE(sensor_with_id(all, "extruder_tool_end"));
    CHECK(std::none_of(all.begin(), all.end(),
                       [](const PathSensor& s) { return s.can_toggle || s.expected.has_value(); }));
    CHECK_FALSE(b.set_path_sensor_enabled("lane1_prep", false).success());
}

TEST_CASE("AFC with several heads keeps each head's sensors off the shared route",
          "[ams][afc][path-sensors]") {
    AmsBackendAfcTestHelper b;
    b.initialize_test_lanes_with_slots(2);
    for (const char* name : {"extruder", "extruder1"}) {
        auto& head = AfcTestAccess::extruder_sensors(b)[name];
        head.start_sensor_fitted = true;
        head.end_sensor_fitted = false;
    }
    const auto all = b.path_sensors();
    REQUIRE(sensor_with_id(all, "extruder1_tool_start"));
    CHECK_FALSE(sensor_with_id(all, "extruder1_tool_start")->shared_route);
    CHECK_FALSE(sensor_with_id(all, "extruder_tool_start")->shared_route);
}
