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

TEST_CASE("needs_control_migration only when a read config disagrees", "[mpc_migration]") {
    const struct {
        ControlType current;
        CalibMethod target;
        bool migrate;
    } rows[] = {
        {ControlType::PID, CalibMethod::MPC, true},
        {ControlType::MPC, CalibMethod::PID, true},
        {ControlType::PID, CalibMethod::PID, false},
        {ControlType::MPC, CalibMethod::MPC, false},
        // Non-Kalico firmware answers no query: never rewrite a config not read
        {ControlType::UNKNOWN, CalibMethod::PID, false},
        {ControlType::UNKNOWN, CalibMethod::MPC, false},
    };
    for (const auto& r : rows) {
        CAPTURE(static_cast<int>(r.current), static_cast<int>(r.target));
        CHECK(PIDCalibrationPanel::needs_control_migration(r.current, r.target) == r.migrate);
    }
}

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

// Round trip through the real editor

TEST_CASE("PID -> MPC -> PID round trip leaves no MPC keys active", "[mpc_migration]") {
    KlipperConfigEditor editor;
    const std::string original = "[extruder]\n"
                                 "step_pin: PA1\n"
                                 "control: pid\n"
                                 "pid_kp: 22.865\n"
                                 "pid_ki: 1.292\n"
                                 "pid_kd: 101.178\n";

    // Forward: the panel's migration.
    auto to_mpc = editor.apply_edits(
        original, "extruder",
        PIDCalibrationPanel::build_control_migration_edits(CalibMethod::MPC, 50, "fan"));
    REQUIRE(to_mpc.has_value());
    REQUIRE(to_mpc->find("control: mpc") != std::string::npos);
    REQUIRE(to_mpc->find("heater_power: 50") != std::string::npos);
    REQUIRE(to_mpc->find("\ncooling_fan: fan") != std::string::npos);

    // A hand-written config carrying the thermal model in the section itself.
    auto calibrated = editor.apply_edits(
        *to_mpc, "extruder",
        {
            {ConfigEdit::Type::ADD_KEY, "block_heat_capacity", "22.7"},
            {ConfigEdit::Type::ADD_KEY, "sensor_responsiveness", "0.148"},
            {ConfigEdit::Type::ADD_KEY, "ambient_transfer", "0.148"},
            {ConfigEdit::Type::ADD_KEY, "fan_ambient_transfer", "0.05, 0.1, 0.2"},
        });
    REQUIRE(calibrated.has_value());

    // Reverse: back to PID.
    auto to_pid = editor.apply_edits(
        *calibrated, "extruder",
        PIDCalibrationPanel::build_control_migration_edits(CalibMethod::PID, 50));
    REQUIRE(to_pid.has_value());

    REQUIRE(to_pid->find("control: pid") != std::string::npos);
    REQUIRE(to_pid->find("control: mpc") == std::string::npos);

    // REMOVE_KEY comments keys out rather than deleting the line, so assert on
    // the active form: no MPC key may survive at the start of a line.
    for (const char* key : {"heater_power", "block_heat_capacity", "sensor_responsiveness",
                            "ambient_transfer", "fan_ambient_transfer", "cooling_fan"}) {
        const std::string active = "\n" + std::string(key) + ":";
        INFO("MPC key still active after reverse migration: " << key);
        REQUIRE(to_pid->find(active) == std::string::npos);
    }

    // The PID values the heater needs are untouched.
    REQUIRE(to_pid->find("pid_kp: 22.865") != std::string::npos);
    REQUIRE(to_pid->find("step_pin: PA1") != std::string::npos);
}

// Klipper's autosave block

TEST_CASE("Migration edits leave the SAVE_CONFIG block untouched", "[mpc_migration]") {
    // Klipper refuses to start with "autosave state corrupted" if a "#*# " line
    // appears above the autosave header, so edits must never reach past it.
    KlipperConfigEditor editor;
    const std::string autosave =
        "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
        "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
        "#*#\n"
        "#*# [extruder]\n"
        "#*# control = pid\n"
        "#*# pid_kp = 35.492\n"
        "#*# block_heat_capacity = 8.88445\n";
    const std::string content = "[extruder]\nstep_pin: PA1\ncontrol: pid\n\n" + autosave;

    for (auto target : {CalibMethod::MPC, CalibMethod::PID}) {
        auto result = editor.apply_edits(
            content, "extruder", PIDCalibrationPanel::build_control_migration_edits(target, 50));
        REQUIRE(result.has_value());

        INFO("target = " << (target == CalibMethod::MPC ? "mpc" : "pid"));
        // The block survives verbatim...
        REQUIRE(result->find(autosave) != std::string::npos);
        // ...and nothing was inserted above the header.
        REQUIRE(result->find("#*# ") == result->find(autosave));
    }
}

// Sections whose control key lives in the autosave block

TEST_CASE("Migration works when the section has no active control key", "[mpc_migration]") {
    // Klipper's SAVE_CONFIG writes `control` into the autosave block, not the
    // section, so a real [extruder] often names it only in a comment. The edits
    // must still take, in both directions.
    KlipperConfigEditor editor;
    const std::string content = "[extruder]\n"
                                "step_pin: PA1\n"
                                "#control: mpc\n"
                                "#heater_power: 70\n"
                                "sensor_type: ATC Semitec 104NT-4-R025H42G\n"
                                "\n"
                                "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
                                "#*# [extruder]\n"
                                "#*# control = pid\n";

    SECTION("to MPC") {
        auto result = editor.apply_edits(
            content, "extruder",
            PIDCalibrationPanel::build_control_migration_edits(CalibMethod::MPC, 50));
        REQUIRE(result.has_value());
        REQUIRE(result->find("\ncontrol: mpc") != std::string::npos);
        REQUIRE(result->find("\nheater_power: 50") != std::string::npos);
    }

    SECTION("to PID") {
        auto result = editor.apply_edits(
            content, "extruder",
            PIDCalibrationPanel::build_control_migration_edits(CalibMethod::PID, 50));
        REQUIRE(result.has_value());
        REQUIRE(result->find("\ncontrol: pid") != std::string::npos);
    }
}

// cooling_fan offer for heaters already on MPC

TEST_CASE("cooling_fan is offered only to an MPC heater with a free part fan", "[mpc_migration]") {
    const auto offers = PIDCalibrationPanel::offers_cooling_fan;
    CHECK(offers(ControlType::MPC, CalibMethod::MPC, false, "fan"));

    CHECK_FALSE(offers(ControlType::MPC, CalibMethod::MPC, true, "fan"));
    CHECK_FALSE(offers(ControlType::MPC, CalibMethod::MPC, false, ""));
    CHECK_FALSE(offers(ControlType::PID, CalibMethod::MPC, false, "fan"));
    CHECK_FALSE(offers(ControlType::MPC, CalibMethod::PID, false, "fan"));
    CHECK_FALSE(offers(ControlType::UNKNOWN, CalibMethod::MPC, false, "fan"));
}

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

TEST_CASE("A confirmed rewrite runs only while the promise it showed still holds",
          "[mpc_migration]") {
    using P = PIDCalibrationPanel;
    CHECK(P::migration_still_valid(true, true, false));
    CHECK_FALSE(P::migration_still_valid(true, false, false));
    CHECK_FALSE(P::migration_still_valid(true, false, true));
    CHECK(P::migration_still_valid(false, false, true));
    CHECK_FALSE(P::migration_still_valid(false, false, false));
    CHECK_FALSE(P::migration_still_valid(false, true, false));
}

TEST_CASE("A nozzle defaults to MPC where the firmware has it; a bed keeps what it runs",
          "[mpc_migration][pid_intro]") {
    using P = PIDCalibrationPanel;
    using H = P::Heater;
    CHECK(P::default_method(H::EXTRUDER, ControlType::PID, true) == CalibMethod::MPC);
    CHECK(P::default_method(H::EXTRUDER, ControlType::PID, false) == CalibMethod::PID);
    CHECK(P::default_method(H::EXTRUDER, ControlType::UNKNOWN, false) == CalibMethod::PID);
    CHECK(P::default_method(H::BED, ControlType::PID, true) == CalibMethod::PID);
    CHECK(P::default_method(H::BED, ControlType::MPC, true) == CalibMethod::MPC);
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
