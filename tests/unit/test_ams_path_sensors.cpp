// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// classify_path_truth(): how far a lane's filament is drawn given its sensors, and which sensor
// contradicts the tracked position. The shapes are real support cases: an MMU that thinks it is
// loaded with the toolhead sensor open, filament stuck at the gate after an unload, a runout's
// tail, and the load/unload transients where a sensor flips before the position updates.

#include "ams_path_sensors.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::classify_path_truth;
using helix::path_sensor_marks;
using helix::PathConflict;
using helix::PathSegment;
using helix::PathSensor;
using helix::PathSensorMarks;
using helix::PathSensorPlace;
using helix::PathSensorState;
using helix::PathTruth;
using helix::PathTruthTracker;

namespace {

constexpr auto T = PathSensorState::Triggered;
constexpr auto E = PathSensorState::Empty;

PathSensor sensor(const char* id, PathSensorPlace place, PathSensorState state,
                  std::optional<bool> expected = std::nullopt, int slot = -1, int unit = -1) {
    PathSensor s;
    s.id = id;
    s.place = place;
    s.state = state;
    s.expected = expected;
    s.slot = slot;
    s.unit = unit;
    return s;
}

/// An ERCF route: gate entry, gate (shared exit), extruder entry, toolhead.
std::vector<PathSensor> ercf(PathSensorState entry, PathSensorState gate, PathSensorState extruder,
                             PathSensorState toolhead, std::optional<bool> gate_expected,
                             std::optional<bool> extruder_expected,
                             std::optional<bool> toolhead_expected) {
    return {sensor("mmu_entry_0", PathSensorPlace::LaneEntry, entry, std::nullopt, 0, 0),
            sensor("mmu_shared_exit", PathSensorPlace::HubOutput, gate, gate_expected, -1, 0),
            sensor("extruder", PathSensorPlace::ExtruderEntry, extruder, extruder_expected),
            sensor("toolhead", PathSensorPlace::Toolhead, toolhead, toolhead_expected)};
}

constexpr uint32_t kLong = 60000;

} // namespace

TEST_CASE("The drawn tip and the conflicting sensor follow the position and the sensors",
          "[ams][path-sensors]") {
    constexpr auto D = PathSensorState::Disabled;
    constexpr auto U = PathSensorState::Unknown;
    constexpr auto Past = PathConflict::TrackedPastEmpty;
    constexpr auto Beyond = PathConflict::SeenBeyondTracked;
    constexpr auto Agree = PathConflict::None;
    struct Row {
        const char* name;
        PathSegment tracked;
        PathSensorState entry, gate, extruder, toolhead;
        bool gate_expected, extruder_expected, toolhead_expected;
        bool busy;
        uint32_t held_ms, settled_ms;
        PathSegment drawn;
        PathConflict conflict;
        int sensor; ///< index of the reported sensor, -1 with no conflict
        bool shown;
    };
    constexpr auto kNoz = PathSegment::NOZZLE;
    constexpr auto kOut = PathSegment::OUTPUT;
    constexpr auto kTh = PathSegment::TOOLHEAD;
    const Row rows[] = {
        {"loaded, toolhead open: drawn to the extruder sensor's filament", kNoz, T, T, T, E, true,
         true, true, false, kLong, kLong, kTh, Past, 3, true},
        {"stuck at the gate after an unload", PathSegment::SPOOL, T, T, E, E, false, false, false,
         false, kLong, kLong, kOut, Beyond, 1, true},
        {"loaded and every sensor agrees", kNoz, T, T, T, T, true, true, true, false, kLong, kLong,
         kNoz, Agree, -1, false},
        {"parked and every sensor agrees", PathSegment::SPOOL, T, E, E, E, false, false, false,
         false, kLong, kLong, PathSegment::PREP, Agree, -1, false},
        // The spool ran out: the entry cleared while the strand still runs to the nozzle.
        {"a runout's tail bounds nothing", kNoz, E, T, T, T, true, true, true, false, kLong, kLong,
         kNoz, Agree, -1, false},
        {"a disabled sensor", kNoz, T, T, T, D, true, true, true, false, kLong, kLong, kNoz, Agree,
         -1, false},
        {"an unknown sensor", kNoz, T, T, T, U, true, true, true, false, kLong, kLong, kNoz, Agree,
         -1, false},
        {"the most downstream disagreement is reported", kNoz, T, T, E, E, true, true, true, false,
         kLong, kLong, kOut, Past, 3, true},
        // Homing to the extruder sensor: it triggers before the position reaches it.
        {"ahead of the position while busy: drawn, not flagged", kOut, T, T, T, E, true, false,
         false, true, 500, 0, kTh, Beyond, 2, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto route = ercf(row.entry, row.gate, row.extruder, row.toolhead, row.gate_expected,
                          row.extruder_expected, row.toolhead_expected);
        route[0].expected = true;
        const auto truth =
            classify_path_truth(row.tracked, route, row.busy, row.held_ms, row.settled_ms);
        CHECK(truth.drawn == row.drawn);
        CHECK(truth.conflict == row.conflict);
        if (row.sensor >= 0) {
            CHECK(truth.conflict_sensor == row.sensor);
        }
        CHECK(truth.conflict_shown == row.shown);
    }

    // With no extruder sensor the tip stops short of the open toolhead sensor.
    auto route = ercf(T, T, T, E, true, std::nullopt, true);
    route.erase(route.begin() + 2);
    const auto truth = classify_path_truth(kNoz, route, false, kLong, kLong);
    CHECK(truth.drawn == kOut);
    CHECK(truth.conflict == Past);
    CHECK(truth.conflict_sensor == 2);
}

TEST_CASE("Tracker: a flip back inside the hold restarts the clock", "[ams][path-sensors]") {
    PathTruthTracker tracker;
    const auto conflict = ercf(T, T, T, E, true, true, true);
    const auto agrees = ercf(T, T, T, T, true, true, true);

    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 0).conflict_shown);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 14000).conflict_shown);
    CHECK(tracker.update(PathSegment::NOZZLE, agrees, true, 14050).conflict == PathConflict::None);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 14100).conflict_shown);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, conflict, true, 15000).conflict_shown);
    REQUIRE(tracker.recheck_at_ms().has_value());
    CHECK(*tracker.recheck_at_ms() == 14100 + helix::kPathConflictBusyHoldMs);
    CHECK(tracker.update(PathSegment::NOZZLE, conflict, true, 29100).conflict_shown);
}

TEST_CASE("Tracker: another sensor taking over restarts the clock", "[ams][path-sensors]") {
    PathTruthTracker tracker;
    // The toolhead sensor reads empty under a loaded position...
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, ercf(T, T, T, E, true, true, true), true, 0)
                    .conflict_shown);
    // ...then the position backs off to the extruder, which reads empty too: the same kind of
    // conflict on another sensor, timed from now.
    const auto extruder_empty = ercf(T, T, E, E, true, true, false);
    CHECK_FALSE(tracker.update(PathSegment::TOOLHEAD, extruder_empty, true, 14000).conflict_shown);
    CHECK_FALSE(
        tracker.update(PathSegment::TOOLHEAD, extruder_empty, true, helix::kPathConflictBusyHoldMs)
            .conflict_shown);
    CHECK(tracker
              .update(PathSegment::TOOLHEAD, extruder_empty, true,
                      14000 + helix::kPathConflictBusyHoldMs)
              .conflict_shown);
}

TEST_CASE("Tracker: going idle shows a held conflict after the idle settle",
          "[ams][path-sensors]") {
    PathTruthTracker tracker;
    const auto route = ercf(T, T, T, E, true, true, true);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, route, true, 0).conflict_shown);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, route, false, 5000).conflict_shown);
    REQUIRE(tracker.recheck_at_ms().has_value());
    CHECK(*tracker.recheck_at_ms() == 5000 + helix::kPathConflictIdleSettleMs);
    CHECK_FALSE(tracker.update(PathSegment::NOZZLE, route, false, 6999).conflict_shown);
    CHECK(tracker.update(PathSegment::NOZZLE, route, false, 7000).conflict_shown);
    CHECK_FALSE(tracker.recheck_at_ms().has_value());
}

TEST_CASE("A lane's route holds its own sensors, its unit's hub and the toolhead",
          "[ams][path-sensors]") {
    std::vector<PathSensor> all = {
        sensor("toolhead", PathSensorPlace::Toolhead, T),
        sensor("mmu_entry_0", PathSensorPlace::LaneEntry, T, std::nullopt, 0, 0),
        sensor("mmu_entry_5", PathSensorPlace::LaneEntry, T, std::nullopt, 5, 1),
        sensor("unit1:mmu_shared_exit", PathSensorPlace::HubOutput, T, std::nullopt, -1, 1),
        sensor("unit0:mmu_shared_exit", PathSensorPlace::HubOutput, T, std::nullopt, -1, 0),
        sensor("mmu_exit_5", PathSensorPlace::LaneExit, T, std::nullopt, 5, 1),
        sensor("extruder1_tool_start", PathSensorPlace::ExtruderEntry, E),
    };
    all.back().shared_route = false; // one head of several: on no lane's route
    const auto route = helix::route_sensors(all, 5, 1);
    std::vector<std::string> ids;
    for (const auto& s : route) {
        ids.push_back(s.id);
    }
    CHECK(ids == std::vector<std::string>{"mmu_entry_5", "mmu_exit_5", "unit1:mmu_shared_exit",
                                          "toolhead"});
}

TEST_CASE("path_sensor_marks: one mark per band, the downstream sensor speaking for a shared one",
          "[ams][path-sensors]") {
    std::vector<PathSensor> route = {
        sensor("mmu_exit_1", PathSensorPlace::LaneExit, PathSensorState::Disabled),
        sensor("mmu_shared_exit", PathSensorPlace::HubOutput, PathSensorState::Triggered),
        sensor("extruder", PathSensorPlace::ExtruderEntry, PathSensorState::Disabled),
        sensor("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    route[1].homing_target = true;
    PathTruth truth;
    truth.conflict_sensor = 3;
    truth.conflict = PathConflict::TrackedPastEmpty;

    // A conflict not yet shown marks nothing. The lane exit's band is off; the toolhead band
    // follows the enabled toolhead sensor.
    const PathSensorMarks m = path_sensor_marks(route, truth);
    CHECK(m.conflict == PathSegment::NONE);
    CHECK(m.homing == PathSegment::OUTPUT);
    CHECK(m.disabled == (1u << static_cast<unsigned>(PathSegment::LANE)));

    truth.conflict_shown = true;
    CHECK(path_sensor_marks(route, truth).conflict == PathSegment::TOOLHEAD);

    // A disabled toolhead sensor greys the band its extruder sensor shares.
    route[3].state = PathSensorState::Disabled;
    route[2].state = PathSensorState::Triggered;
    CHECK(path_sensor_marks(route, truth).disabled ==
          ((1u << static_cast<unsigned>(PathSegment::LANE)) |
           (1u << static_cast<unsigned>(PathSegment::TOOLHEAD))));
}
