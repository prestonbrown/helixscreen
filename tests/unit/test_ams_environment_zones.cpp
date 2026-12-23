// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_environment_zone.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;

TEST_CASE("Zones come back ordered by their lowest gate", "[ams][dryer][zones]") {
    // Interleaved gates: the second box's lanes are not contiguous.
    const auto zones =
        derive_environment_zones({"h_b", "h_a", "h_b", "h_a"}, {"s_b", "s_a", "s_b", "s_a"}, 4);

    REQUIRE(zones.size() == 2);
    CHECK(zones[0].gates == std::vector<int>{0, 2});
    CHECK(zones[1].gates == std::vector<int>{1, 3});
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

// Zone selector strategy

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
