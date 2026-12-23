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
                 "Path sensors readout: one row per sensor with its title, state, alert and switch",
                 "[ams][path-sensors][ui]") {
    std::vector<PathSensor> all = {
        make("mmu_entry_1", PathSensorPlace::LaneEntry, PathSensorState::Triggered, 1),
        make("mmu_exit_1", PathSensorPlace::LaneExit, PathSensorState::Disabled, 1),
        make("mmu_entry_2", PathSensorPlace::LaneEntry, PathSensorState::Unknown, 2),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    all[0].can_toggle = true;
    all[1].can_toggle = true;
    const auto rows = helix::ui::path_sensor_rows(all, "");
    REQUIRE(rows.size() == all.size());
    for (size_t i = 0; i < rows.size(); ++i) {
        CAPTURE(i);
        // The row edits its own sensor, titled by its place, with the firmware's name beneath.
        CHECK(rows[i].klipper_name == all[i].id);
        CHECK(rows[i].name == helix::ui::path_sensor_place(all[i]));
        CHECK(rows[i].detail == all[i].id);
        CHECK_FALSE(rows[i].alert);
    }
    // A lane's entry and exit, and two lanes' entries, are told apart.
    CHECK(rows[0].name != rows[1].name);
    CHECK(rows[0].name != rows[2].name);
    // A shared sensor's place says nothing of a lane.
    PathSensor head = all[3];
    head.slot = 3;
    CHECK(helix::ui::path_sensor_place(head) == helix::ui::path_sensor_place(all[3]));

    // The state follows the reading; unknown shows none.
    CHECK_FALSE(rows[0].state.empty());
    CHECK_FALSE(rows[1].state.empty());
    CHECK_FALSE(rows[3].state.empty());
    CHECK(rows[2].state.empty());
    CHECK(rows[0].state != rows[1].state);
    CHECK(rows[0].state != rows[3].state);
    CHECK(rows[1].state != rows[3].state);

    // A switch only where the firmware can turn the sensor off.
    CHECK(rows[0].toggle == RowToggle::Enabled);
    CHECK(rows[0].toggle_value);
    CHECK(rows[1].toggle == RowToggle::Enabled);
    CHECK_FALSE(rows[1].toggle_value);
    CHECK(rows[2].toggle == RowToggle::None);

    // Only the conflicting sensor is a warning, and a homing move's target says so.
    all[3].homing_target = true;
    const auto homing = helix::ui::path_sensor_rows(all, "toolhead");
    CHECK_FALSE(homing[0].alert);
    CHECK(homing[3].alert);
    CHECK_FALSE(homing[3].state.empty());
    CHECK(homing[3].state != rows[3].state);
    CHECK(homing[3].state != rows[0].state);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: the summary counts sensors and disabled ones",
                 "[ams][path-sensors][ui]") {
    std::vector<PathSensor> all = {
        make("mmu_exit_0", PathSensorPlace::LaneExit, PathSensorState::Triggered, 0),
        make("extruder", PathSensorPlace::ExtruderEntry, PathSensorState::Disabled),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    const auto counts = helix::ui::path_sensor_counts(all);
    CHECK(counts.total == 3);
    CHECK(counts.disabled == 1);
    const std::string with_disabled = helix::ui::path_sensors_summary(all);

    // The disabled count shows only while a sensor is disabled.
    all[1].state = PathSensorState::Triggered;
    CHECK(helix::ui::path_sensors_summary(all) != with_disabled);
    CHECK(with_disabled.find(helix::ui::path_sensors_summary(all)) == 0);
}
