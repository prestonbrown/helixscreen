// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The path sensors readout: one sensor_row per sensor, and the device operations summary.

#include "ui_ams_path_sensors_overlay.h"

#include "../helix_test_fixture.h"
#include "ams_path_sensors.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PathSensor;
using helix::PathSensorPlace;
using helix::PathSensorState;
using helix::sensors::RowToggle;

namespace {

PathSensor make(const char* id, PathSensorPlace place, PathSensorState state, int slot = -1) {
    PathSensor s;
    s.id = id;
    s.place = place;
    s.state = state;
    s.slot = slot;
    return s;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: one row per sensor, in order, titled by place",
                 "[ams][path-sensors][ui]") {
    const std::vector<PathSensor> all = {
        make("mmu_entry_1", PathSensorPlace::LaneEntry, PathSensorState::Triggered, 1),
        make("mmu_exit_1", PathSensorPlace::LaneExit, PathSensorState::Triggered, 1),
        make("mmu_entry_2", PathSensorPlace::LaneEntry, PathSensorState::Empty, 2),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    const auto rows = helix::ui::path_sensor_rows(all, "");
    REQUIRE(rows.size() == all.size());
    std::vector<std::string> titles;
    for (size_t i = 0; i < rows.size(); ++i) {
        // The row edits its own sensor, titled by its place, with the firmware's name beneath.
        CHECK(rows[i].klipper_name == all[i].id);
        CHECK(rows[i].name == helix::ui::path_sensor_place(all[i]));
        CHECK(rows[i].detail == all[i].id);
        titles.push_back(rows[i].name);
    }
    // A lane's entry and exit, and two lanes' entries, are told apart.
    CHECK(titles[0] != titles[1]);
    CHECK(titles[0] != titles[2]);
    // A shared sensor's place says nothing of a lane.
    PathSensor head = all[3];
    head.slot = 3;
    head.place = PathSensorPlace::Toolhead;
    CHECK(helix::ui::path_sensor_place(head) == helix::ui::path_sensor_place(all[3]));
}

TEST_CASE_METHOD(HelixTestFixture, "Path sensors readout: a row's state follows its reading",
                 "[ams][path-sensors][ui]") {
    const auto state_of = [](PathSensorState st, bool homing = false) {
        PathSensor s = make("toolhead", PathSensorPlace::Toolhead, st);
        s.homing_target = homing;
        return helix::ui::path_sensor_rows({s}, "")[0].state;
    };
    const std::string filament = state_of(PathSensorState::Triggered);
    const std::string empty = state_of(PathSensorState::Empty);
    const std::string disabled = state_of(PathSensorState::Disabled);
    CHECK_FALSE(filament.empty());
    CHECK_FALSE(empty.empty());
    CHECK_FALSE(disabled.empty());
    CHECK(filament != empty);
    CHECK(filament != disabled);
    CHECK(empty != disabled);
    // Unknown shows no state; a homing move's target says so over its reading.
    CHECK(state_of(PathSensorState::Unknown).empty());
    const std::string homing = state_of(PathSensorState::Empty, true);
    CHECK_FALSE(homing.empty());
    CHECK(homing != empty);
    CHECK(homing != filament);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: only the conflicting sensor is drawn as a warning",
                 "[ams][path-sensors][ui]") {
    const std::vector<PathSensor> all = {
        make("extruder", PathSensorPlace::ExtruderEntry, PathSensorState::Triggered),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    const auto rows = helix::ui::path_sensor_rows(all, "toolhead");
    CHECK_FALSE(rows[0].alert);
    CHECK(rows[1].alert);
    for (const auto& row : helix::ui::path_sensor_rows(all, "")) {
        CHECK_FALSE(row.alert);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: a switch only where the firmware can turn the sensor off",
                 "[ams][path-sensors][ui]") {
    PathSensor exit = make("mmu_exit_1", PathSensorPlace::LaneExit, PathSensorState::Empty, 1);
    exit.can_toggle = true;
    auto row = helix::ui::path_sensor_rows({exit}, "")[0];
    CHECK(row.toggle == RowToggle::Enabled);
    CHECK(row.toggle_value);

    exit.state = PathSensorState::Disabled;
    row = helix::ui::path_sensor_rows({exit}, "")[0];
    CHECK(row.toggle == RowToggle::Enabled);
    CHECK_FALSE(row.toggle_value);

    exit.can_toggle = false;
    CHECK(helix::ui::path_sensor_rows({exit}, "")[0].toggle == RowToggle::None);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: the summary counts sensors and disabled ones",
                 "[ams][path-sensors][ui]") {
    std::vector<PathSensor> all = {
        make("mmu_exit_0", PathSensorPlace::LaneExit, PathSensorState::Triggered, 0),
        make("extruder", PathSensorPlace::ExtruderEntry, PathSensorState::Disabled),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    auto counts = helix::ui::path_sensor_counts(all);
    CHECK(counts.total == 3);
    CHECK(counts.disabled == 1);
    const std::string with_disabled = helix::ui::path_sensors_summary(all);

    all[1].state = PathSensorState::Triggered;
    counts = helix::ui::path_sensor_counts(all);
    CHECK(counts.total == 3);
    CHECK(counts.disabled == 0);
    // The disabled count shows only while a sensor is disabled.
    CHECK(helix::ui::path_sensors_summary(all) != with_disabled);
    CHECK(with_disabled.find(helix::ui::path_sensors_summary(all)) == 0);
}
