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

TEST_CASE_METHOD(HelixTestFixture, "Path sensors readout: a row says what its sensor reads",
                 "[ams][path-sensors][ui]") {
    PathSensor exit = make("mmu_exit_1", PathSensorPlace::LaneExit, PathSensorState::Empty, 1);
    exit.can_toggle = true;

    SECTION("a switchable sensor's toggle shows it enabled") {
        const auto row = helix::ui::path_sensor_row(exit, false, "Gate 2");
        CHECK(row.klipper_name == "mmu_exit_1");
        CHECK(row.name == "Gate 2 exit");
        CHECK(row.detail == "mmu_exit_1");
        CHECK(row.state == "Empty");
        CHECK_FALSE(row.alert);
        CHECK(row.toggle == RowToggle::Enabled);
        CHECK(row.toggle_value);
    }
    SECTION("disabled: the toggle is off") {
        exit.state = PathSensorState::Disabled;
        const auto row = helix::ui::path_sensor_row(exit, false, "Gate 2");
        CHECK(row.state == "Disabled");
        CHECK_FALSE(row.toggle_value);
    }
    SECTION("the conflicting sensor is drawn in the warning style") {
        CHECK(helix::ui::path_sensor_row(exit, true, "Gate 2").alert);
    }
    SECTION("a read-only sensor has no switch") {
        exit.can_toggle = false;
        CHECK(helix::ui::path_sensor_row(exit, false, "Gate 2").toggle == RowToggle::None);
    }
    SECTION("a homing move's target says so") {
        PathSensor head = make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty);
        head.homing_target = true;
        CHECK(helix::ui::path_sensor_row(head, false, "").state == "Homing");
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Path sensors readout: the summary counts sensors and disabled ones",
                 "[ams][path-sensors][ui]") {
    std::vector<PathSensor> all = {
        make("mmu_exit_0", PathSensorPlace::LaneExit, PathSensorState::Triggered, 0),
        make("extruder", PathSensorPlace::ExtruderEntry, PathSensorState::Disabled),
        make("toolhead", PathSensorPlace::Toolhead, PathSensorState::Empty),
    };
    CHECK(helix::ui::path_sensors_summary(all) == "3 sensors · 1 disabled");
    all.resize(1);
    CHECK(helix::ui::path_sensors_summary(all) == "1 sensor");
}
