// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_mpc_migration.cpp
 * @brief Unit tests for heater control-type migration between PID and MPC
 *
 * Tests:
 * - Which (current, target) pairs require a config migration
 * - The config edits each migration direction produces
 * - A PID -> MPC -> PID round trip through the real config editor
 */

#include "../../include/klipper_config_editor.h"
#include "../../include/ui_panel_calibration_pid.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::system::ConfigEdit;
using helix::system::KlipperConfigEditor;
using ControlType = PIDCalibrationPanel::ControlType;
using CalibMethod = PIDCalibrationPanel::CalibMethod;

namespace {

/// The value a SET_VALUE/ADD_KEY edit assigns to `key`, or "" when absent.
std::string value_of(const std::vector<ConfigEdit>& edits, const std::string& key) {
    for (const auto& e : edits) {
        if (e.type != ConfigEdit::Type::REMOVE_KEY && e.key == key)
            return e.value;
    }
    return "";
}

} // namespace

// build_control_migration_edits()

TEST_CASE("Migrating to MPC names the part fan unless the section names a fan", "[mpc_migration]") {
    KlipperConfigEditor editor;
    const auto edits =
        PIDCalibrationPanel::build_control_migration_edits(CalibMethod::MPC, 50, "fan");

    auto added = editor.apply_edits("[extruder]\nstep_pin: PA1\n", "extruder", edits);
    REQUIRE(added.has_value());
    CHECK(added->find("\ncooling_fan: fan") != std::string::npos);

    // Kalico reads any fan object; a user's own choice is not ours to replace.
    auto kept =
        editor.apply_edits("[extruder]\ncooling_fan: fan_generic nozzle\n", "extruder", edits);
    REQUIRE(kept.has_value());
    CHECK(kept->find("cooling_fan: fan_generic nozzle") != std::string::npos);
    CHECK(kept->find("cooling_fan: fan\n") == std::string::npos);

    CHECK(value_of(PIDCalibrationPanel::build_control_migration_edits(CalibMethod::MPC, 50),
                   "cooling_fan")
              .empty());
    CHECK(value_of(PIDCalibrationPanel::build_control_migration_edits(CalibMethod::PID, 50, "fan"),
                   "cooling_fan")
              .empty());
}

// cooling_fan offer for heaters already on MPC

TEST_CASE("The cooling_fan edit adds the fan and touches nothing else", "[mpc_migration]") {
    KlipperConfigEditor editor;
    const auto edits = PIDCalibrationPanel::build_cooling_fan_edits("fan_generic part");
    REQUIRE(edits.size() == 1);

    const auto added =
        editor.apply_edits("[extruder]\ncontrol: mpc\nheater_power: 50\n", "extruder", edits);
    REQUIRE(added);
    CHECK(added->find("\ncooling_fan: fan_generic part") != std::string::npos);
    CHECK(added->find("control: mpc") != std::string::npos);
    CHECK(added->find("heater_power: 50") != std::string::npos);

    const auto kept = editor.apply_edits("[extruder]\ncooling_fan: fan\n", "extruder", edits);
    REQUIRE(kept);
    CHECK(kept->find("cooling_fan: fan\n") != std::string::npos);
    CHECK(kept->find("fan_generic part") == std::string::npos);

    CHECK(PIDCalibrationPanel::build_cooling_fan_edits("").empty());
}

TEST_CASE("A heater card names the switch only when the config changes",
          "[mpc_migration][pid_intro]") {
    using P = PIDCalibrationPanel;
    using N = P::HeaterNote;
    CHECK(P::heater_note(ControlType::PID, CalibMethod::MPC) == N::SwitchesToMpc);
    CHECK(P::heater_note(ControlType::MPC, CalibMethod::PID) == N::SwitchesToPid);
    CHECK(P::heater_note(ControlType::PID, CalibMethod::PID) == N::StaysPid);
    CHECK(P::heater_note(ControlType::MPC, CalibMethod::MPC) == N::StaysMpc);
    // An unread config is never promised a rewrite.
    CHECK(P::heater_note(ControlType::UNKNOWN, CalibMethod::MPC) == N::StaysMpc);
}

TEST_CASE("Measuring the part fan lengthens an MPC nozzle run only", "[mpc_migration][pid_intro]") {
    using helix::calibration::heater_calibration_seconds;
    using helix::calibration::HeaterPricing;
    HeaterPricing nozzle;
    nozzle.climb_rate = 0.25f;
    nozzle.mpc = true;
    HeaterPricing with_fan = nozzle;
    with_fan.measure_fan = true;
    CHECK(heater_calibration_seconds(with_fan) > heater_calibration_seconds(nozzle));

    nozzle.mpc = with_fan.mpc = false;
    CHECK(heater_calibration_seconds(with_fan) == heater_calibration_seconds(nozzle));

    HeaterPricing bed;
    bed.bed = bed.mpc = true;
    HeaterPricing bed_fan = bed;
    bed_fan.measure_fan = true;
    CHECK(heater_calibration_seconds(bed_fan) == heater_calibration_seconds(bed));
}
