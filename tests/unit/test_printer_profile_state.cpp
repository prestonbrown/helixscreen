// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "printer_detector.h"
#include "printer_profile_state.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("PrinterProfileState resolves a type once and honours external persistence",
          "[printer_state][profile][1401]") {
    LVGLTestFixture fixture;
    PrinterProfileState profile;
    profile.init_subjects(false);

    // No database entry: the strategy follows the probe.
    REQUIRE(profile.set_printer_type("Unknown Printer", true, false));
    CHECK(profile.printer_type() == "Unknown Printer");
    CHECK(profile.z_offset_calibration_strategy() == ZOffsetCalibrationStrategy::PROBE_CALIBRATE);
    CHECK(std::string(lv_subject_get_string(profile.get_printer_type_subject())) ==
          "Unknown Printer");
    CHECK(lv_subject_get_int(profile.get_z_offset_can_save_subject()) == 1);

    // Same type, same strategy: nothing to do.
    CHECK_FALSE(profile.set_printer_type("Unknown Printer", true, false));

    // A module that persists the offset forces FIRMWARE_MANAGED on re-resolution.
    REQUIRE(profile.set_external_persistence(true));
    CHECK_FALSE(profile.set_external_persistence(true));
    REQUIRE(profile.set_printer_type("Unknown Printer", true, false));
    CHECK(profile.z_offset_calibration_strategy() == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    CHECK(lv_subject_get_int(profile.get_z_offset_can_save_subject()) == 0);

    // Refuted: the type-derived strategy comes back.
    REQUIRE(profile.set_external_persistence(false));
    REQUIRE(profile.set_printer_type("Unknown Printer", false, false));
    CHECK(profile.z_offset_calibration_strategy() == ZOffsetCalibrationStrategy::ENDSTOP);
    CHECK(lv_subject_get_int(profile.get_z_offset_can_save_subject()) == 1);

    profile.deinit_subjects();
}

TEST_CASE("PrinterProfileState merges firmware option defaults as deltas",
          "[printer_state][profile]") {
    PrinterProfileState profile;
    CHECK(profile.merge_firmware_option_defaults({{"bed_mesh", true}}));
    CHECK_FALSE(profile.merge_firmware_option_defaults({{"bed_mesh", true}}));
    CHECK(profile.merge_firmware_option_defaults({{"priming", false}}));
    CHECK(profile.merge_firmware_option_defaults({{"bed_mesh", false}}));
}

TEST_CASE("PrinterProfileState synthesizes the timelapse option only while available",
          "[printer_state][profile]") {
    PrinterProfileState profile;

    profile.apply_dynamic_options(false, true, true);
    const auto* tl = profile.pre_print_option_set().find("timelapse");
    REQUIRE(tl != nullptr);
    CHECK(tl->default_enabled);

    profile.apply_dynamic_options(false, true, false);
    CHECK(profile.pre_print_option_set().options.size() == 1);
    CHECK_FALSE(profile.pre_print_option_set().find("timelapse")->default_enabled);

    profile.apply_dynamic_options(false, false, false);
    CHECK(profile.pre_print_option_set().find("timelapse") == nullptr);
}

TEST_CASE("PrinterProfileState offers the heat soak macro as a pre-start step, off by default",
          "[printer_state][profile][heat_soak]") {
    PrinterProfileState profile;

    profile.apply_dynamic_options(false, false, false);
    CHECK(profile.pre_print_option_set().find("heat_soak") == nullptr);

    profile.set_heat_soak_macro("CHAMBER_SOAK");
    profile.apply_dynamic_options(false, false, false);
    const auto* soak = profile.pre_print_option_set().find("heat_soak");
    REQUIRE(soak != nullptr);
    CHECK_FALSE(soak->default_enabled);
    REQUIRE(soak->strategy_kind == PrePrintStrategyKind::PreStartGcode);
    const auto* line = std::get_if<PrePrintStrategyPreStartGcode>(&soak->strategy);
    REQUIRE(line != nullptr);
    // The macro runs with its own defaults, and only when the toggle is on.
    CHECK(line->gcode_template == "CHAMBER_SOAK");
    CHECK_FALSE(line->emit_when_disabled);
    CHECK(render_pre_start_gcode(*soak, true) == "CHAMBER_SOAK");

    profile.apply_dynamic_options(false, false, false);
    CHECK(profile.pre_print_option_set().options.size() == 1);

    profile.set_heat_soak_macro("");
    profile.apply_dynamic_options(false, false, false);
    CHECK(profile.pre_print_option_set().find("heat_soak") == nullptr);
}

TEST_CASE("PrinterProfileState knows which printers cannot print from a dot-directory",
          "[printer_state][profile][staging]") {
    LVGLTestFixture fixture;
    PrinterProfileState profile;
    profile.init_subjects(false);

    REQUIRE(profile.set_printer_type("FlashForge Adventurer 5M (ForgeX)", true, false));
    CHECK(profile.klipper_hides_dot_dirs());
    REQUIRE(profile.set_printer_type("FlashForge Adventurer 5M Pro (ForgeX)", true, false));
    CHECK(profile.klipper_hides_dot_dirs());
    REQUIRE(profile.set_printer_type("FlashForge Adventurer 5X", true, false));
    CHECK(profile.klipper_hides_dot_dirs());
    // Stock firmware and everything else print from .helix_temp as before.
    REQUIRE(profile.set_printer_type("FlashForge Adventurer 5M", true, false));
    CHECK_FALSE(profile.klipper_hides_dot_dirs());
    REQUIRE(profile.set_printer_type("Unknown Printer", true, false));
    CHECK_FALSE(profile.klipper_hides_dot_dirs());
}

TEST_CASE("PrinterProfileState knows which firmware turns the heaters off on a print error",
          "[printer_state][profile][print_completion]") {
    LVGLTestFixture fixture;
    PrinterProfileState profile;
    profile.init_subjects(false);

    REQUIRE(profile.set_printer_type("Creality K2 Plus (Jacobean firmware)", true, false));
    CHECK(profile.firmware_owns_error_heaters());
    // Creality's firmware and everything else get the app's shutdown.
    REQUIRE(profile.set_printer_type("Creality K2 Plus", true, false));
    CHECK_FALSE(profile.firmware_owns_error_heaters());
    REQUIRE(profile.set_printer_type("Unknown Printer", true, false));
    CHECK_FALSE(profile.firmware_owns_error_heaters());
}

TEST_CASE("Z-offset tune hint claims auto-save only where something persists it",
          "[printer_state][profile][zoffset][save-toggle]") {
    using S = ZOffsetCalibrationStrategy;
    using H = ZOffsetTuneHint;

    struct Row {
        S strategy;
        bool provider; ///< an installed persistence provider
        bool firmware; ///< the firmware persists the offset
        bool per_tool; ///< a tool change re-applies a stored offset
        bool save_on;
        bool per_head;
        H hint;
    };
    const Row rows[] = {
        // A strategy with its own Save step points at it, unless the user turned it off (#1766).
        {S::PROBE_CALIBRATE, false, true, false, true, false, H::SAVE_ON_CONTROLS},
        {S::ENDSTOP, false, false, true, true, false, H::SAVE_ALL_HEADS},
        {S::ENDSTOP, false, false, false, true, false, H::SAVE_ON_CONTROLS},
        {S::PROBE_CALIBRATE, false, true, false, false, false, H::TEMPORARY},
        {S::ENDSTOP, false, true, true, false, false, H::TEMPORARY_TOOL_CHANGE},
        // Firmware-managed has no Save step to turn off.
        {S::FIRMWARE_MANAGED, false, true, false, true, false, H::AUTO_SAVED},
        {S::FIRMWARE_MANAGED, false, true, false, false, false, H::AUTO_SAVED},
        // A provider is proof on its own.
        {S::FIRMWARE_MANAGED, true, false, false, true, false, H::AUTO_SAVED},
        {S::FIRMWARE_MANAGED, true, false, true, true, false, H::AUTO_SAVED},
        {S::FIRMWARE_MANAGED, false, false, false, true, false, H::TEMPORARY},
        {S::FIRMWARE_MANAGED, false, false, true, true, false, H::TEMPORARY_TOOL_CHANGE},
        {S::FIRMWARE_MANAGED, false, false, true, false, false, H::TEMPORARY_TOOL_CHANGE},
        // Per-head storage saves the mounted head, whatever the save setting.
        {S::FIRMWARE_MANAGED, true, true, false, true, true, H::AUTO_SAVED_PER_HEAD},
        {S::FIRMWARE_MANAGED, true, true, false, false, true, H::AUTO_SAVED_PER_HEAD},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.strategy), row.provider, row.firmware, row.per_tool,
                row.save_on, row.per_head);
        CHECK(resolve_z_offset_tune_hint(row.strategy, row.provider, row.firmware, row.per_tool,
                                         row.save_on, row.per_head) == row.hint);
    }
}

TEST_CASE("A firmware-managed printer the database gives a save target saves there",
          "[printer_state][profile][zoffset][save_strategy]") {
    using S = ZOffsetCalibrationStrategy;

    CHECK(resolve_z_offset_save_strategy(S::FIRMWARE_MANAGED, "probe", false) ==
          S::PROBE_CALIBRATE);
    CHECK(resolve_z_offset_save_strategy(S::FIRMWARE_MANAGED, "endstop", false) == S::ENDSTOP);
    // No target: the firmware persists the offset, or nothing can.
    CHECK(resolve_z_offset_save_strategy(S::FIRMWARE_MANAGED, "", false) == S::FIRMWARE_MANAGED);
    CHECK(resolve_z_offset_save_strategy(S::FIRMWARE_MANAGED, "bogus", false) ==
          S::FIRMWARE_MANAGED);
    // An installed persistence provider already saves it; a second save would stack.
    CHECK(resolve_z_offset_save_strategy(S::FIRMWARE_MANAGED, "probe", true) ==
          S::FIRMWARE_MANAGED);
    // A calibration strategy with its own save keeps it.
    CHECK(resolve_z_offset_save_strategy(S::ENDSTOP, "probe", false) == S::ENDSTOP);
    CHECK(resolve_z_offset_save_strategy(S::PROBE_CALIBRATE, "endstop", false) ==
          S::PROBE_CALIBRATE);
}

TEST_CASE("PrinterProfileState publishes each database printer's Z-offset strategy and hint",
          "[printer_state][profile][zoffset][save_strategy][per_head]") {
    using S = ZOffsetCalibrationStrategy;
    using H = ZOffsetTuneHint;
    LVGLTestFixture fixture;
    PrinterProfileState profile;
    profile.init_subjects(false);
    auto hint = [&] {
        return static_cast<H>(lv_subject_get_int(profile.get_z_offset_tune_hint_subject()));
    };
    auto can_save = [&] { return lv_subject_get_int(profile.get_z_offset_can_save_subject()); };
    auto reapplied = [&] {
        return lv_subject_get_int(profile.get_z_offset_reapplied_per_head_subject());
    };

    const char* const firmware_managed[] = {
        "FlashForge Adventurer 5M (ForgeX)", "FlashForge Adventurer 5M Pro (ForgeX)",
        "FlashForge Adventurer 5X",          "FlashForge Creator 5",
        "FlashForge Creator 5 Pro",          "Artillery M1 Pro"};
    for (const char* type : firmware_managed) {
        INFO(type);
        REQUIRE(profile.set_printer_type(type, true, false));
        CHECK(profile.z_offset_calibration_strategy() == S::FIRMWARE_MANAGED);
        CHECK(hint() == H::AUTO_SAVED);
    }
    // No save target in the database: nothing to save, nothing re-applied.
    REQUIRE(profile.set_printer_type("FlashForge Creator 5 Pro", true, false));
    CHECK(profile.z_offset_save_strategy() == S::FIRMWARE_MANAGED);
    CHECK(can_save() == 0);
    CHECK(reapplied() == 0);
    // The Creator 5 line hides the paper test by database whatever the firmware.
    CHECK(PrinterDetector::hide_manual_z_calibration("FlashForge Creator 5"));
    CHECK(PrinterDetector::hide_manual_z_calibration("FlashForge Creator 5 Pro"));

    // Z-Mod's per-head storage, found by discovery: re-applied and saved per head,
    // whatever the saving setting says.
    CHECK(profile.set_z_offset_per_head(true));
    CHECK(reapplied() == 1);
    REQUIRE(profile.set_printer_type("FlashForge Creator 5 Pro", true, false));
    CHECK(hint() == H::AUTO_SAVED_PER_HEAD);
    profile.set_z_offset_save_enabled(false);
    CHECK(hint() == H::AUTO_SAVED_PER_HEAD);
    profile.set_z_offset_save_enabled(true);
    CHECK(profile.set_z_offset_per_head(false));
    CHECK(reapplied() == 0);

    // A printer with a Save step points at it.
    REQUIRE(profile.set_printer_type("Unknown Printer", true, false));
    CHECK(can_save() == 1);
    CHECK(hint() == H::SAVE_ON_CONTROLS);

    // The U1 re-applies the mounted head's stored offset at every tool change, so an
    // adjustment lasts until the next pickup unless a Save folds it into every head's.
    REQUIRE(profile.set_printer_type("Snapmaker U1", true, false));
    CHECK(profile.z_offset_calibration_strategy() == S::FIRMWARE_MANAGED);
    CHECK(profile.z_offset_save_strategy() == S::PROBE_CALIBRATE);
    CHECK(can_save() == 1);
    CHECK(profile.z_offset_reapplied_per_head());
    CHECK(reapplied() == 1);
    CHECK(hint() == H::SAVE_ALL_HEADS);
    CHECK(profile.z_offset_cal_refused());
    CHECK(lv_subject_get_int(profile.get_z_offset_cal_refused_subject()) == 1);

    // A provider latching later already saves: no Save step of ours on top.
    REQUIRE(profile.set_external_persistence(true));
    REQUIRE(profile.set_printer_type("Snapmaker U1", true, false));
    CHECK(hint() == H::AUTO_SAVED);
    CHECK(can_save() == 0);
    REQUIRE(profile.set_external_persistence(false));
    REQUIRE(profile.set_printer_type("Snapmaker U1", true, false));
    CHECK(hint() == H::SAVE_ALL_HEADS);

    profile.deinit_subjects();
}

TEST_CASE("PrinterProfileState republishes the tune hint when Z-offset saving changes",
          "[printer_state][profile][zoffset][save-toggle]") {
    LVGLTestFixture fixture;
    PrinterProfileState profile;
    profile.init_subjects(false);
    auto hint = [&] {
        return static_cast<ZOffsetTuneHint>(
            lv_subject_get_int(profile.get_z_offset_tune_hint_subject()));
    };

    REQUIRE(profile.set_printer_type("Unknown Printer", true, false));
    REQUIRE(hint() == ZOffsetTuneHint::SAVE_ON_CONTROLS);

    CHECK(profile.set_z_offset_save_enabled(false));
    CHECK(hint() == ZOffsetTuneHint::TEMPORARY);
    CHECK_FALSE(profile.set_z_offset_save_enabled(false));

    // A type change keeps honouring the setting.
    REQUIRE(profile.set_printer_type("Snapmaker U1", true, false));
    CHECK(hint() == ZOffsetTuneHint::TEMPORARY_TOOL_CHANGE);
    REQUIRE(profile.set_printer_type("Unknown Printer", true, false));
    CHECK(hint() == ZOffsetTuneHint::TEMPORARY);

    CHECK(profile.set_z_offset_save_enabled(true));
    CHECK(hint() == ZOffsetTuneHint::SAVE_ON_CONTROLS);

    profile.deinit_subjects();
}

// Z-offset calibration strategy: what holds Z0
//
// Klipper registers Z_ENDSTOP_CALIBRATE and Z_OFFSET_APPLY_ENDSTOP only when
// [stepper_z] sets position_endstop, i.e. Z homes on a switch
// (klippy/extras/manual_probe.py). On such a printer Z0 is the endstop, so a
// probe used only for leveling must not take the save: Z_OFFSET_APPLY_PROBE
// would write a z_offset that never moves Z0.

TEST_CASE("Z-offset strategy follows what holds Z0 when the database names none",
          "[printer_state][profile][zoffset_strategy]") {
    using S = ZOffsetCalibrationStrategy;
    const auto pick = [](std::string_view db, bool probe, bool endstop, std::string_view kin) {
        return resolve_z_offset_calibration_strategy(db, probe, endstop, kin);
    };

    // Stock Voron 2.4: Z switch, probe for QGL and mesh. A Klicky with a
    // homing_override that still homes Z on its switch reports the same.
    CHECK(pick("", true, true, "corexy") == S::ENDSTOP);
    // Ender with a mesh-only BLTouch and the stock Z switch.
    CHECK(pick("", true, true, "cartesian") == S::ENDSTOP);
    // Tap, or any probe used as probe:z_virtual_endstop: no position_endstop.
    CHECK(pick("", true, false, "corexy") == S::PROBE_CALIBRATE);
    // Beacon or Cartographer as the virtual endstop: the probe strategy, whose
    // command the panel maps to the scanner's own calibrate.
    CHECK(pick("", true, false, "cartesian") == S::PROBE_CALIBRATE);
    // No probe: the endstop, whether or not the reading is in yet.
    CHECK(pick("", false, true, "cartesian") == S::ENDSTOP);
    CHECK(pick("", false, false, "") == S::ENDSTOP);
    CHECK(pick("", false, false, "corexy") == S::ENDSTOP);
}

TEST_CASE("Z-offset strategy named by the database wins over Z0",
          "[printer_state][profile][zoffset_strategy]") {
    using S = ZOffsetCalibrationStrategy;
    CHECK(resolve_z_offset_calibration_strategy("probe_calibrate", true, true, "corexy") ==
          S::PROBE_CALIBRATE);
    CHECK(resolve_z_offset_calibration_strategy("firmware_managed", true, true, "corexy") ==
          S::FIRMWARE_MANAGED);
    CHECK(resolve_z_offset_calibration_strategy("firmware_managed", true, false, "corexy") ==
          S::FIRMWARE_MANAGED);
    CHECK(resolve_z_offset_calibration_strategy("endstop", true, false, "delta") == S::ENDSTOP);
}

TEST_CASE("Z-offset strategy on a delta uses only commands Klipper registers there",
          "[printer_state][profile][zoffset_strategy]") {
    using S = ZOffsetCalibrationStrategy;
    // A delta has no [stepper_z], so no Z_ENDSTOP_CALIBRATE. probe.py registers
    // PROBE_CALIBRATE on any kinematics.
    for (const char* kin : {"delta", "rotary_delta", "deltesian", "winch"}) {
        INFO(kin);
        CHECK(resolve_z_offset_calibration_strategy("", true, false, kin) == S::PROBE_CALIBRATE);
        CHECK(resolve_z_offset_calibration_strategy("", false, false, kin) == S::FIRMWARE_MANAGED);
    }
}

TEST_CASE("PrinterProfileState: the database names what holds Z0 on switch-homed probe printers",
          "[printer_state][profile][zoffset_strategy]") {
    using S = ZOffsetCalibrationStrategy;
    LVGLTestFixture fixture;

    const auto resolve = [](const std::string& type, bool z_endstop, bool persisted) {
        PrinterProfileState profile;
        profile.init_subjects(false);
        profile.set_z_homing(z_endstop, "corexy");
        profile.set_external_persistence(persisted);
        profile.set_printer_type(type, true, false);
        const S strategy = profile.z_offset_calibration_strategy();
        profile.deinit_subjects();
        return strategy;
    };

    // The AD5M homes Z on a Z-max switch (position_endstop 220), and its
    // absolute bed mesh puts Z0 on the nozzle probe: a position_endstop
    // change is cancelled by the next BED_MESH_CALIBRATE.
    CHECK(resolve("FlashForge Adventurer 5M", true, false) == S::PROBE_CALIBRATE);
    CHECK(resolve("FlashForge Adventurer 5M Pro", true, false) == S::PROBE_CALIBRATE);
    // ZMOD's SET_GCODE_OFFSET store still owns the offset there.
    CHECK(resolve("FlashForge Adventurer 5M", true, true) == S::FIRMWARE_MANAGED);
    // COSMOS homes Z on its PG8 switch with a zero-referenced mesh, and its own
    // CALIBRATE_Z_OFFSET saves with Z_OFFSET_APPLY_ENDSTOP.
    CHECK(resolve("Elegoo Centauri Carbon", true, false) == S::ENDSTOP);
    // Simple AF K1C: the load cell is the Z endstop, no position_endstop.
    CHECK(resolve("Creality K1C", false, false) == S::PROBE_CALIBRATE);
}

TEST_CASE("PrinterProfileState: a probe-less delta's offset is temporary, not auto-saved",
          "[printer_state][profile][zoffset_strategy]") {
    // Stock Klipper persists no SET_GCODE_OFFSET, so the FIRMWARE_MANAGED a
    // delta lands on for want of Z_ENDSTOP_CALIBRATE must not claim a save.
    LVGLTestFixture fixture;
    PrinterProfileState profile;
    profile.init_subjects(false);

    profile.set_z_homing(false, "delta");
    REQUIRE(profile.set_printer_type("Unknown Printer", false, false));
    CHECK(profile.z_offset_calibration_strategy() == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED);
    CHECK(lv_subject_get_int(profile.get_z_offset_tune_hint_subject()) ==
          static_cast<int>(ZOffsetTuneHint::TEMPORARY));

    profile.deinit_subjects();
}
