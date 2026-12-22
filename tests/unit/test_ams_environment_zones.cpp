// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_environment_zone.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;

namespace {

/// Shared enclosure: Happy Hare's scalar form reaches the collapse as one name
/// repeated per gate, so both config shapes take the same path.
std::vector<std::string> repeated(const std::string& name, int count) {
    return std::vector<std::string>(static_cast<size_t>(count), name);
}

} // namespace

TEST_CASE("A mixed rig splits into heated and passive zones", "[ams][dryer][zones][mixed]") {
    // One QuattroBox (gates 0-3, shared heater + chamber sensor) beside a
    // two-lane EMU (gates 4-5, own sensor each, no heater).
    std::vector<std::string> heaters = repeated("heater_generic MMU_heater", 4);
    heaters.emplace_back(""); // gate 4, EMU
    heaters.emplace_back(""); // gate 5, EMU
    std::vector<std::string> sensors = repeated("temperature_sensor MMU_Chamber", 4);
    sensors.emplace_back("temperature_sensor Lane_0");
    sensors.emplace_back("temperature_sensor Lane_1");

    const auto zones = derive_environment_zones(heaters, sensors, 6);

    REQUIRE(zones.size() == 3);
    CHECK(zones[0].gates == std::vector<int>{0, 1, 2, 3});
    CHECK(zones[0].dryer.supported);
    CHECK(zones[1].gates == std::vector<int>{4});
    CHECK_FALSE(zones[1].dryer.supported);
    CHECK(zones[2].gates == std::vector<int>{5});
    CHECK_FALSE(zones[2].dryer.supported);
}

TEST_CASE("Zones come back ordered by their lowest gate", "[ams][dryer][zones]") {
    // Interleaved gates: the second box's lanes are not contiguous.
    const auto zones =
        derive_environment_zones({"h_b", "h_a", "h_b", "h_a"}, {"s_b", "s_a", "s_b", "s_a"}, 4);

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].gates == std::vector<int>{0, 2});
    CHECK(zones[1].gates == std::vector<int>{1, 3});
}

TEST_CASE("Short or empty lists derive only what they cover", "[ams][dryer][zones][bounds]") {
    struct Row {
        const char* name;
        std::vector<std::string> heaters;
        std::vector<std::string> sensors;
        int gates;
        std::vector<std::vector<int>> zones;
    };
    const Row rows[] = {
        // A rig that gained a gate without gaining a sensor reads nothing past the list.
        {"fewer sensors than gates", {}, {"temperature_sensor Lane_0"}, 4, {{0}}},
        {"no environment hardware", {}, {}, 4, {}},
        {"zero gates", {"h"}, {"s"}, 0, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto zones = derive_environment_zones(row.heaters, row.sensors, row.gates);
        REQUIRE(zones.size() == row.zones.size());
        for (size_t i = 0; i < zones.size(); ++i) {
            CHECK(zones[i].gates == row.zones[i]);
        }
    }
}

// Zone drying state

TEST_CASE("Gate states fold into the zone's drying state", "[ams][dryer][zones][state]") {
    struct Row {
        const char* name;
        std::vector<int> gates;
        std::vector<std::string> states;
        ZoneDryingState expected;
    };
    const Row rows[] = {
        {"no gate in the cycle", {0, 1}, {"", "", "", ""}, ZoneDryingState::Idle},
        {"an active gate", {2, 3}, {"", "", "active", ""}, ZoneDryingState::Active},
        // A backend capping simultaneous heaters leaves later zones waiting.
        {"a queued gate", {1}, {"active", "queued"}, ZoneDryingState::Queued},
        {"another zone's activity", {2, 3}, {"active", "queued", "", ""}, ZoneDryingState::Idle},
        {"active outranks queued", {0, 1}, {"queued", "active"}, ZoneDryingState::Active},
        {"finished", {0, 1}, {"complete", "complete"}, ZoneDryingState::Complete},
        // Happy Hare emits 'canceled' and its header documents 'cancelled'.
        {"one L", {0}, {"canceled"}, ZoneDryingState::Cancelled},
        {"two Ls", {0}, {"cancelled"}, ZoneDryingState::Cancelled},
        {"partly canceled", {0, 1}, {"complete", "canceled"}, ZoneDryingState::Cancelled},
        {"gates past the list", {5, 6}, {"active"}, ZoneDryingState::Idle},
        {"no gates", {}, {"active"}, ZoneDryingState::Idle},
        {"unrecognized", {0}, {"drying-ish"}, ZoneDryingState::Idle},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(fold_zone_drying_state(row.gates, row.states) == row.expected);
    }
}

TEST_CASE("Nothing is queued behind a cycle that is not running", "[ams][dryer][zones][state]") {
    EnvironmentZone idle_a;
    idle_a.dryer.supported = true;
    idle_a.state = ZoneDryingState::Idle;
    EnvironmentZone idle_b;
    idle_b.dryer.supported = true;
    idle_b.state = ZoneDryingState::Idle;
    std::vector<EnvironmentZone> zones = {idle_a, idle_b};

    queue_zones_waiting_for_the_cap(zones);

    // Two heated zones with nothing running stay Idle; neither is waiting on a cycle.
    CHECK(zones[0].state == ZoneDryingState::Idle);
    CHECK(zones[1].state == ZoneDryingState::Idle);
}

// Zone selector strategy

namespace {

std::vector<EnvironmentZone> zones_with(std::initializer_list<bool> dryer_supported) {
    std::vector<EnvironmentZone> zs;
    int i = 0;
    for (bool sup : dryer_supported) {
        EnvironmentZone z;
        z.id = "z" + std::to_string(i);
        z.gates = {i++};
        z.dryer.supported = sup;
        zs.push_back(std::move(z));
    }
    return zs;
}

} // namespace

TEST_CASE("The zone set picks single, tabs or list", "[ams][dryer][zones][selector]") {
    struct Row {
        const char* name;
        std::vector<EnvironmentZone> zones;
        ZonePresentation expected;
    };
    const Row rows[] = {
        {"no zones", {}, ZonePresentation::Single},
        {"one heated", zones_with({true}), ZonePresentation::Single},
        {"one passive", zones_with({false}), ZonePresentation::Single},
        {"two heated", zones_with({true, true}), ZonePresentation::Tabs},
        {"four heated", zones_with({true, true, true, true}), ZonePresentation::Tabs},
        {"all passive", zones_with({false, false, false}), ZonePresentation::Tabs},
        {"five", zones_with({true, true, true, true, true}), ZonePresentation::List},
        // A tab would hide that one box has no controls until it is picked.
        {"mixed pair", zones_with({true, false}), ZonePresentation::List},
        {"mixed three", zones_with({true, false, false}), ZonePresentation::List},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(select_zone_presentation(row.zones) == row.expected);
    }
}

TEST_CASE("A zone folds its gates' drying states as it is derived", "[ams][dryer][zones]") {
    // One heated enclosure over gates 0-3, and a separate box on gate 4.
    std::vector<std::string> heaters = repeated("heater_generic Box_A", 4);
    heaters.push_back("heater_generic Box_B");
    std::vector<std::string> sensors = repeated("temperature_sensor Chamber_A", 4);
    sensors.push_back("temperature_sensor Chamber_B");

    // Box A is waiting on Box B's heater: a capped rig leaves it queued.
    const std::vector<std::string> per_gate_state = {"queued", "queued", "queued", "queued",
                                                     "active"};

    const auto zones = derive_environment_zones(heaters, sensors, 5, per_gate_state);

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].state == ZoneDryingState::Queued);
    CHECK(zones[1].state == ZoneDryingState::Active);
}

// One clamp for what a dryer accepts, shared by every surface that offers a
// preset: the value shown is the value sent.
TEST_CASE("DryerInfo clamps a request to what the dryer accepts", "[ams][dryer][1299]") {
    helix::DryerInfo dryer;
    dryer.min_temp_c = 35.0f;
    dryer.max_temp_c = 60.0f;
    dryer.max_duration_min = 720;

    CHECK(dryer.clamp_temp(80.0f) == 60.0f);
    CHECK(dryer.clamp_temp(20.0f) == 35.0f);
    CHECK(dryer.clamp_temp(50.0f) == 50.0f);

    // Minute granularity by default: only the ceiling applies.
    CHECK(dryer.clamp_duration(90) == 90);
    CHECK(dryer.clamp_duration(900) == 720);

    // Whole-hour firmware: round up, never below one step.
    dryer.duration_step_min = 60;
    CHECK(dryer.clamp_duration(90) == 120);
    CHECK(dryer.clamp_duration(240) == 240);
    CHECK(dryer.clamp_duration(10) == 60);
    CHECK(dryer.clamp_duration(0) == 60);
    CHECK(dryer.clamp_duration(900) == 720);

    // A dryer with a shortest cycle raises a shorter request to it, in whole steps.
    dryer.duration_step_min = 30;
    dryer.min_duration_min = 90;
    CHECK(dryer.clamp_duration(30) == 90);
    CHECK(dryer.clamp_duration(150) == 150);

    // An unset range clamps nothing.
    helix::DryerInfo open;
    open.min_temp_c = 0.0f;
    open.max_temp_c = 0.0f;
    CHECK(open.clamp_temp(95.0f) == 95.0f);
}
