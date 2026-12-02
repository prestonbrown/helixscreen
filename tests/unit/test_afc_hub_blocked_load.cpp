// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_hub_blocked_load.cpp
 * @brief AFC's "Hub not clear when trying to load" fault (#2186): which lane is in the
 *        hub, read from the status, the actions offered, and the lane-move command.
 */

#include "../test_helpers/afc_test_fixtures.h"
#include "ams_backend_mock.h"
#include "ams_lane_move.h"
#include "error_event.h"

#include <algorithm>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendAfcTestHelper;
using helix::AmsBackendMock;
using helix::ClassifyContext;
using helix::ILaneMove;

namespace {

/// AFC.py TOOL_LOAD's refusal for lane3, first line as Klipper prints it.
const std::string kLane3Refused = "!! lane3 Hub not clear when trying to load.";

/// Four lanes (lane1..lane4, T0..T3) through one hub, the hub reading filament.
void setup_hub(AmsBackendAfcTestHelper& afc, const std::string& hub = "Turtle_1") {
    afc.initialize_test_lanes_with_slots(4);
    for (const char* lane : {"lane1", "lane2", "lane3", "lane4"}) {
        afc.set_lane_hub_routing(lane, hub);
    }
    afc.set_hub_sensor(hub, true);
}

std::optional<helix::ErrorEvent> refused(AmsBackendAfcTestHelper& afc,
                                         const std::string& line = kLane3Refused) {
    ClassifyContext paused;
    paused.is_paused = true;
    return afc.classify_error(line, paused);
}

const helix::RecoveryAction* find_action(const helix::ErrorEvent& e, const std::string& tag) {
    const auto it = std::find_if(e.recovery_actions.begin(), e.recovery_actions.end(),
                                 [&](const helix::RecoveryAction& a) { return a.log_tag == tag; });
    return it == e.recovery_actions.end() ? nullptr : &*it;
}

} // namespace

TEST_CASE("AFC hub-blocked load: the lane in the hub is the lane the toolhead last held",
          "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    setup_hub(afc);
    // A toolchange from lane2 to lane3: lane2 unloads, then lane3's load is refused.
    afc.feed_afc_state({{"current_load", "lane2"}});
    afc.feed_afc_state({{"current_load", nullptr}});

    const auto e = refused(afc);
    REQUIRE(e);
    REQUIRE(e->hub_blocked);
    CHECK(e->hub_blocked->loading_lane == 2);
    CHECK(e->hub_blocked->hub_lane == 1);
    CHECK(e->hub_blocked->hub_lane_name == "lane2");
    CHECK(e->detail == "lane3 couldn't load: lane2's filament is still in the hub.");
    CHECK(e->hub_blocked->clear_text == "The hub is clear. lane3 can load now.");

    // Load and Resume first (the primary slot), Eject for the lane IN the hub, Recover.
    REQUIRE(e->recovery_actions.size() == 3);
    const auto& load = e->recovery_actions[0];
    CHECK(load.log_tag == "afc::load_and_resume");
    CHECK(load.gcode == "T2\nRESUME");
    CHECK(load.label == "Load T2 and Resume");
    CHECK(load.needs_hot_nozzle);
    CHECK(load.requires_paused);
    CHECK(e->recovery_actions[1].gcode == "LANE_UNLOAD LANE=lane2");
    CHECK(e->recovery_actions[1].label == "Eject lane2");
    CHECK(e->recovery_actions[2].gcode == "AFC_RESET");
}

TEST_CASE("AFC hub-blocked load: a lane AFC places on the shared path is the one in the hub",
          "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    setup_hub(afc);
    helix::AfcTestAccess::lane_sensors(afc)["lane4"].status = "Tool Unloading";
    helix::AfcTestAccess::lane_sensors(afc)["lane1"].status = "Loaded";

    const auto e = refused(afc);
    REQUIRE(e);
    REQUIRE(e->hub_blocked);
    CHECK(e->hub_blocked->hub_lane == 3);
    const auto* eject = find_action(*e, "afc::lane_unload");
    REQUIRE(eject != nullptr);
    CHECK(eject->gcode == "LANE_UNLOAD LANE=lane4");
}

TEST_CASE("AFC hub-blocked load: the hub's only other lane is the one in it",
          "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    afc.initialize_test_lanes_with_slots(4);
    afc.set_lane_hub_routing("lane1", "Turtle_1");
    afc.set_lane_hub_routing("lane3", "Turtle_1");
    afc.set_lane_hub_routing("lane2", "Turtle_2");
    afc.set_lane_hub_routing("lane4", "direct");
    afc.set_hub_sensor("Turtle_1", true);

    const auto e = refused(afc);
    REQUIRE(e);
    REQUIRE(e->hub_blocked);
    CHECK(e->hub_blocked->hub_lane == 0);
}

TEST_CASE("AFC hub-blocked load: a hub the status cannot attribute names no lane",
          "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    setup_hub(afc);

    const auto e = refused(afc);
    REQUIRE(e);
    REQUIRE(e->hub_blocked);
    CHECK(e->hub_blocked->loading_lane == 2);
    CHECK(e->hub_blocked->hub_lane == -1);
    CHECK(e->hub_blocked->hub_lane_name.empty());
    CHECK(e->detail == "lane3 couldn't load: filament is still in the hub.");
    // No lane to eject; the load still waits on the hub.
    CHECK(find_action(*e, "afc::lane_unload") == nullptr);
    CHECK(find_action(*e, "afc::load_and_resume") != nullptr);
    CHECK(find_action(*e, "afc::reset") != nullptr);
}

TEST_CASE("AFC hub-blocked load: the refusal outside a paused print is not this fault",
          "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    setup_hub(afc);
    const auto e = afc.classify_error(kLane3Refused, ClassifyContext{});
    CHECK_FALSE((e && e->hub_blocked.has_value()));
}

TEST_CASE("AFC hub-blocked load: the standing fault carries the same wording",
          "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    setup_hub(afc);
    afc.feed_afc_state({{"current_load", "lane2"}});
    afc.feed_afc_state({{"current_load", nullptr}});
    helix::AfcTestAccess::error_state(afc) = true;

    const auto e = afc.current_error_with_cause(
        "lane3 Hub not clear when trying to load.\nPlease check that hub does not contain "
        "broken filament and is clear");
    REQUIRE(e);
    REQUIRE(e->hub_blocked);
    CHECK(e->hub_blocked->hub_lane == 1);
    CHECK(e->detail == "lane3 couldn't load: lane2's filament is still in the hub.");
}

TEST_CASE("AFC lane move: LANE_MOVE with the lane and signed distance", "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    setup_hub(afc);
    ILaneMove* mover = afc.as<ILaneMove>();
    REQUIRE(mover != nullptr);

    CHECK(mover->move_lane(1, -10.0f).success());
    CHECK(mover->move_lane(3, 5.0f).success());
    CHECK(mover->move_lane(0, 2.5f).success());
    REQUIRE(afc.captured_gcodes.size() == 3);
    CHECK(afc.captured_gcodes[0] == "LANE_MOVE LANE=lane2 DISTANCE=-10");
    CHECK(afc.captured_gcodes[1] == "LANE_MOVE LANE=lane4 DISTANCE=5");
    CHECK(afc.captured_gcodes[2] == "LANE_MOVE LANE=lane1 DISTANCE=2.5");

    // AFC rejects a zero distance; an unknown lane names nothing to move.
    CHECK_FALSE(mover->move_lane(1, 0.0f).success());
    CHECK_FALSE(mover->move_lane(9, 10.0f).success());
    CHECK(afc.captured_gcodes.size() == 3);
}

TEST_CASE("AFC lane move: the hub reading follows the lane's hub", "[afc][hub_blocked]") {
    AmsBackendAfcTestHelper afc;
    afc.initialize_test_lanes_with_slots(4);
    afc.set_lane_hub_routing("lane1", "Turtle_1");
    afc.set_lane_hub_routing("lane2", "direct");
    afc.set_hub_sensor("Turtle_1", true);
    const ILaneMove* mover = afc.as<ILaneMove>();
    REQUIRE(mover != nullptr);

    CHECK(mover->hub_holds_filament(0) == std::optional<bool>(true));
    afc.set_hub_sensor("Turtle_1", false);
    CHECK(mover->hub_holds_filament(0) == std::optional<bool>(false));
    // A direct lane, and a lane with no routing, have no hub to read.
    CHECK_FALSE(mover->hub_holds_filament(1).has_value());
    CHECK_FALSE(mover->hub_holds_filament(2).has_value());
}

TEST_CASE("Lane move: a backend without the capability offers none", "[afc][hub_blocked]") {
    AmsBackendMock mock(4);
    CHECK(mock.as<ILaneMove>() == nullptr);
}
