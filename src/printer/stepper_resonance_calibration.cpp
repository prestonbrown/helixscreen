// SPDX-License-Identifier: GPL-3.0-or-later

#include "stepper_resonance_calibration.h"

#include "json_utils.h"
#include "printer_discovery.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>

#include "hv/json.hpp"

namespace helix::stepper_resonance_cal {
namespace {

bool has_object(const PrinterDiscovery& hw, const char* name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

/// One way a firmware runs the calibration.
struct Row {
    Procedure procedure;
    bool (*detect)(const PrinterDiscovery& hw);
};

// --- Firmware wrapper: CALIBRATE_VFA ----------------------------------------
//
// Z-Mod's CALIBRATE_VFA T=<n> (c5pro_display_off.cfg) mounts head n, zeroes the
// gcode offset, moves to the bed centre, runs the stock
// STEPPER_RESONANCE_FACTORY_CALIBRATE, parks the head and ends in SAVE_CONFIG.
// It homes as part of mounting, so nothing has to come first.
bool wrapper_detect(const PrinterDiscovery& hw) {
    return hw.has_macro("CALIBRATE_VFA");
}

std::string wrapper_build(const PrinterDiscovery& /*hw*/, int tool) {
    return fmt::format("CALIBRATE_VFA T={}", tool);
}

// --- The stepper_resonance_tester extra ---------------------------------------
//
// The klippy extra registers STEPPER_RESONANCE_SEARCH_CALIBRATE
// STEPPER=<stepper>, which measures one motor through the carriage
// accelerometer and stages its damping for SAVE_CONFIG. The stock
// printer.vibration.cfg wraps both XY motors in
// STEPPER_RESONANCE_FACTORY_CALIBRATE, whose own SAVE_CONFIG is commented out,
// so the result survives a restart only when the caller saves it.
constexpr const char* kTesterObject = "stepper_resonance_tester";
constexpr const char* kFactoryMacro = "STEPPER_RESONANCE_FACTORY_CALIBRATE";

bool tester_detect(const PrinterDiscovery& hw) {
    return has_object(hw, kTesterObject);
}

std::string tester_build(const PrinterDiscovery& hw, int /*tool*/) {
    const std::string calibrate = hw.has_macro(kFactoryMacro)
                                      ? std::string(kFactoryMacro)
                                      : std::string("STEPPER_RESONANCE_SEARCH_CALIBRATE "
                                                    "STEPPER=stepper_x\n"
                                                    "STEPPER_RESONANCE_SEARCH_CALIBRATE "
                                                    "STEPPER=stepper_y");
    return calibrate + "\nSAVE_CONFIG";
}

// --- Firmware wrapper: VFA_COMPENSATION ---------------------------------------
//
// OpenCreator's VFA_COMPENSATION (printer.vibration.cfg) refuses unless every
// head is docked, homes, parks the bare carriage at Z100/X130/Y130, runs
// STEPPER_RESONANCE_FACTORY_CALIBRATE and ends in SAVE_CONFIG. Sending the
// stock macro directly skips the dock check and the park. The macro name alone
// is not the routine: it drives the stepper_resonance_tester extra above.
bool compensation_detect(const PrinterDiscovery& hw) {
    return hw.has_macro("VFA_COMPENSATION") && tester_detect(hw);
}

std::string compensation_build(const PrinterDiscovery& /*hw*/, int /*tool*/) {
    return "VFA_COMPENSATION";
}

// --- Phase stepping: the phase_stepping_calibrate extra -------------------------
//
// Snapmaker's U1 firmware corrects each XY motor's current waveform in the MCU
// ("Motor Vibration Compensation"). Its native STEPPER_RESONANCE_FACTORY_CALIBRATE
// homes, mounts T0, sweeps both motors through the head's accelerometer and
// installs the tables itself: no SAVE_CONFIG, no restart. It publishes
// stepper_resonance_calibrate with the saved switch (auto_enable) and whether
// tables are installed (calibration_valid). PHASE_STEPPING_ENABLE/DISABLE switch
// the compensation until the next G28, which restores the saved switch;
// PHASE_STEPPING_AUTO_ENABLE ENABLE=<0|1> changes the saved switch and applies it.
constexpr const char* kPhaseCalibrateObject = "phase_stepping_calibrate";
constexpr const char* kPhaseStatusObject = "stepper_resonance_calibrate";

bool phase_detect(const PrinterDiscovery& hw) {
    return has_object(hw, kPhaseCalibrateObject);
}

std::string native_factory_build(const PrinterDiscovery& /*hw*/, int /*tool*/) {
    return kFactoryMacro;
}

// --- Snapmaker's stepper_resonance_calibrate extra ----------------------------
//
// U1 boards with a GD32H757 main MCU load printer_v2.cfg, which drives the same
// tester through [stepper_resonance_calibrate]. Its native
// STEPPER_RESONANCE_FACTORY_CALIBRATE homes, mounts T0, zeroes the damping,
// searches both motors and writes the results to its own JSON file, which mclib
// loads at start: SAVE_CONFIG has nothing to save, and the restart it triggers
// only interrupts.
constexpr const char* kSnapmakerCalibrateObject = "stepper_resonance_calibrate";

bool snapmaker_detect(const PrinterDiscovery& hw) {
    return has_object(hw, kSnapmakerCalibrateObject) && tester_detect(hw) && !phase_detect(hw);
}

/// Most specific first: a wrapper that knows the machine outranks the bare
/// extra it drives.
const Row kRows[] = {
    {{"Z-Mod CALIBRATE_VFA", /*per_tool=*/true, /*needs_home=*/true,
      /*restarts_klipper=*/true, wrapper_build},
     wrapper_detect},
    {{"OpenCreator VFA_COMPENSATION", /*per_tool=*/false, /*needs_home=*/false,
      /*restarts_klipper=*/true, compensation_build},
     compensation_detect},
    {{"phase_stepping_calibrate", /*per_tool=*/false, /*needs_home=*/false,
      /*restarts_klipper=*/false, native_factory_build},
     phase_detect},
    {{"stepper_resonance_calibrate", /*per_tool=*/false, /*needs_home=*/false,
      /*restarts_klipper=*/false, native_factory_build},
     snapmaker_detect},
    {{"stepper_resonance_tester", /*per_tool=*/false, /*needs_home=*/true,
      /*restarts_klipper=*/true, tester_build},
     tester_detect},
};

} // namespace

Procedure resolve(const PrinterDiscovery& hw) {
    for (const auto& row : kRows) {
        if (row.detect(hw)) {
            return row.procedure;
        }
    }
    return {};
}

std::string calibrate_gcode(const PrinterDiscovery& hw, int tool) {
    const Procedure p = resolve(hw);
    if (!p.present() || (p.per_tool && tool < 0)) {
        return {};
    }
    return p.build(hw, tool);
}

CompensationToggle compensation_toggle(const PrinterDiscovery& hw,
                                       const CompensationReport& report) {
    CompensationToggle t;
    if (phase_detect(hw)) {
        // Enabling needs installed tables; without them there is nothing to compare.
        if (report.calibrated.value_or(false)) {
            t.enable_gcode = "PHASE_STEPPING_ENABLE";
            t.disable_gcode = "PHASE_STEPPING_DISABLE";
            t.restore_gcode = report.saved_on.value_or(false) ? t.enable_gcode : t.disable_gcode;
        }
        return t;
    }
    // The stock printer.vibration.cfg pair. Prints enable it at start and
    // disable it at the end, so idle is off. Its enable sets fixed numbers; a
    // firmware whose routine saves a calibration restores that instead.
    constexpr const char* kEnable = "STEPPER_RESONANCE_DAMP_ENABLE";
    constexpr const char* kDisable = "STEPPER_RESONANCE_DAMP_DISABLE";
    if (!hw.has_macro(kEnable) || !hw.has_macro(kDisable)) {
        return t;
    }
    t.enable_gcode = kEnable;
    t.disable_gcode = kDisable;
    t.restore_gcode = kDisable;
    t.applies_factory_values = !wrapper_detect(hw) && !compensation_detect(hw);
    return t;
}

std::vector<std::string> required_status_objects(const PrinterDiscovery& hw) {
    if (phase_detect(hw)) {
        return {kPhaseStatusObject};
    }
    return {};
}

CompensationReport report_from_status(const PrinterDiscovery& hw, const nlohmann::json& status) {
    CompensationReport r;
    if (!phase_detect(hw)) {
        return r;
    }
    if (const auto* obj = json_util::find_member(status, kPhaseStatusObject)) {
        r.saved_on = json_util::read_field<bool>(*obj, "auto_enable");
        r.calibrated = json_util::read_field<bool>(*obj, "calibration_valid");
    }
    return r;
}

std::string saved_switch_gcode(const PrinterDiscovery& hw, bool on) {
    if (phase_detect(hw)) {
        return on ? "PHASE_STEPPING_AUTO_ENABLE ENABLE=1" : "PHASE_STEPPING_AUTO_ENABLE ENABLE=0";
    }
    return {};
}

const char* entry_name() {
    return TR_NOOP("Vertical Artifact Compensation");
}

const char* entry_description() {
    return TR_NOOP("Tune the motors to remove fine vertical lines");
}

} // namespace helix::stepper_resonance_cal
