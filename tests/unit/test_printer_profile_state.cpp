// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "printer_detector.h"
#include "printer_profile_state.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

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

    // Every M1D print start measures Z again: nothing to calibrate or save by hand.
    REQUIRE(profile.set_printer_type("Sovol M1D Advanced", true, false));
    CHECK(profile.z_offset_cal_refused());
    CHECK(can_save() == 0);
    CHECK(hint() == H::TEMPORARY);
    REQUIRE(profile.set_printer_type("Snapmaker U1", true, false));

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
