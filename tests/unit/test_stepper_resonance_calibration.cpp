// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_stepper_resonance_calibration.cpp
 * @brief The stepper resonance ("Vertical Artifact Compensation") procedure
 *        table: which routine a printer gets, and the gcode it sends.
 */

#include "printer_discovery.h"
#include "stepper_resonance_calibration.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
namespace cal = helix::stepper_resonance_cal;

namespace {

PrinterDiscovery printer_with(std::initializer_list<const char*> extra) {
    json objects = json::array({"gcode_move", "toolhead", "extruder"});
    for (const char* o : extra) {
        objects.push_back(o);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

constexpr const char* kTester = "stepper_resonance_tester";
constexpr const char* kFactoryMacro = "gcode_macro STEPPER_RESONANCE_FACTORY_CALIBRATE";
constexpr const char* kWrapperMacro = "gcode_macro CALIBRATE_VFA";
constexpr const char* kCompensationMacro = "gcode_macro VFA_COMPENSATION";
// The objects Snapmaker U1 firmware 2.2.0 registers for phase stepping.
constexpr const char* kPhaseCalibrate = "phase_stepping_calibrate";
constexpr const char* kPhaseStatus = "stepper_resonance_calibrate";

PrinterDiscovery phase_stepping_printer() {
    return printer_with(
        {"phase_stepping stepper_x", "phase_stepping stepper_y", kPhaseCalibrate, kPhaseStatus});
}

} // namespace

TEST_CASE("stepper resonance cal: the CALIBRATE_VFA wrapper alone runs per tool",
          "[stepper_resonance_cal]") {
    const PrinterDiscovery hw = printer_with({kWrapperMacro});
    const cal::Procedure p = cal::resolve(hw);
    REQUIRE(p.present());
    CHECK(p.per_tool);
    CHECK(p.needs_home);
    CHECK(p.restarts_klipper);
    CHECK(cal::calibrate_gcode(hw, 0) == "CALIBRATE_VFA T=0");
    CHECK(cal::calibrate_gcode(hw, 3) == "CALIBRATE_VFA T=3");
    // A per-tool routine needs a tool.
    CHECK(cal::calibrate_gcode(hw, -1).empty());
}

TEST_CASE("stepper resonance cal: the bare extra runs the stock macro, then saves",
          "[stepper_resonance_cal]") {
    const PrinterDiscovery hw = printer_with({kTester, kFactoryMacro});
    const cal::Procedure p = cal::resolve(hw);
    REQUIRE(p.present());
    CHECK_FALSE(p.per_tool);
    CHECK(p.needs_home);
    CHECK(p.restarts_klipper);
    CHECK(cal::calibrate_gcode(hw, 0) == "STEPPER_RESONANCE_FACTORY_CALIBRATE\nSAVE_CONFIG");
    // Whole-machine: the tool is ignored, even a negative one.
    CHECK(cal::calibrate_gcode(hw, -1) == cal::calibrate_gcode(hw, 2));
}

TEST_CASE("stepper resonance cal: without the stock macro, each XY motor is searched",
          "[stepper_resonance_cal]") {
    const PrinterDiscovery hw = printer_with({kTester});
    REQUIRE(cal::resolve(hw).present());
    CHECK(cal::calibrate_gcode(hw, 0) == "STEPPER_RESONANCE_SEARCH_CALIBRATE STEPPER=stepper_x\n"
                                         "STEPPER_RESONANCE_SEARCH_CALIBRATE STEPPER=stepper_y\n"
                                         "SAVE_CONFIG");
}

TEST_CASE("stepper resonance cal: the wrapper outranks the extra it drives",
          "[stepper_resonance_cal]") {
    const PrinterDiscovery hw = printer_with({kTester, kFactoryMacro, kWrapperMacro});
    CHECK(cal::resolve(hw).per_tool);
    CHECK(cal::calibrate_gcode(hw, 1) == "CALIBRATE_VFA T=1");
}

TEST_CASE("stepper resonance cal: OpenCreator's VFA_COMPENSATION outranks the extra it wraps",
          "[stepper_resonance_cal]") {
    // OpenCreator's printer.vibration.cfg declares [stepper_resonance_tester],
    // STEPPER_RESONANCE_FACTORY_CALIBRATE and the VFA_COMPENSATION wrapper,
    // which refuses unless every head is docked, homes, parks at
    // Z100/X130/Y130 and saves.
    const PrinterDiscovery hw = printer_with({kTester, kFactoryMacro, kCompensationMacro});
    const cal::Procedure p = cal::resolve(hw);
    REQUIRE(p.present());
    CHECK_FALSE(p.per_tool);
    CHECK_FALSE(p.needs_home);
    CHECK(p.restarts_klipper);
    CHECK(cal::calibrate_gcode(hw, 0) == "VFA_COMPENSATION");
    CHECK(cal::calibrate_gcode(hw, -1) == "VFA_COMPENSATION");
}

TEST_CASE("stepper resonance cal: a VFA_COMPENSATION macro without the extra is no routine",
          "[stepper_resonance_cal]") {
    // The wrapper drives the extra's STEPPER_RESONANCE_FACTORY_CALIBRATE; a
    // same-named macro on a printer without it is somebody else's.
    const PrinterDiscovery hw = printer_with({kCompensationMacro});
    CHECK_FALSE(cal::resolve(hw).present());
    CHECK(cal::calibrate_gcode(hw, 0).empty());
}

TEST_CASE("stepper resonance cal: the stock macro alone is not the routine",
          "[stepper_resonance_cal]") {
    // The macro's search command comes from the extra; without it there is
    // nothing to run.
    const PrinterDiscovery macro_only = printer_with({kFactoryMacro});
    CHECK_FALSE(cal::resolve(macro_only).present());
    CHECK(cal::calibrate_gcode(macro_only, 0).empty());

    const PrinterDiscovery bare = printer_with({});
    const cal::Procedure none = cal::resolve(bare);
    CHECK_FALSE(none.present());
    CHECK_FALSE(none.per_tool);
    CHECK_FALSE(none.restarts_klipper);
    CHECK(std::string(none.name).empty());
    CHECK(cal::calibrate_gcode(bare, 0).empty());
}

TEST_CASE("stepper resonance cal: the compensation toggle needs both damp macros",
          "[stepper_resonance_cal]") {
    constexpr const char* kEnable = "gcode_macro STEPPER_RESONANCE_DAMP_ENABLE";
    constexpr const char* kDisable = "gcode_macro STEPPER_RESONANCE_DAMP_DISABLE";

    CHECK_FALSE(cal::compensation_toggle(printer_with({kTester})).present());
    CHECK_FALSE(cal::compensation_toggle(printer_with({kTester, kEnable})).present());

    const auto stock = cal::compensation_toggle(printer_with({kTester, kEnable, kDisable}));
    REQUIRE(stock.present());
    CHECK(stock.enable_gcode == "STEPPER_RESONANCE_DAMP_ENABLE");
    CHECK(stock.disable_gcode == "STEPPER_RESONANCE_DAMP_DISABLE");
    CHECK(stock.applies_factory_values);
    // Idle is off on these printers: prints switch it on and back off.
    CHECK(stock.restore_gcode == "STEPPER_RESONANCE_DAMP_DISABLE");

    // A firmware that saves its own calibration restores it on enable.
    const auto calibrated =
        cal::compensation_toggle(printer_with({kTester, kCompensationMacro, kEnable, kDisable}));
    REQUIRE(calibrated.present());
    CHECK_FALSE(calibrated.applies_factory_values);
    CHECK_FALSE(cal::compensation_toggle(printer_with({kWrapperMacro, kEnable, kDisable}))
                    .applies_factory_values);
}

TEST_CASE("stepper resonance cal: phase stepping runs the native command, saving nothing",
          "[stepper_resonance_cal]") {
    const PrinterDiscovery hw = phase_stepping_printer();
    const cal::Procedure p = cal::resolve(hw);
    REQUIRE(p.present());
    CHECK_FALSE(p.per_tool);
    // The command homes and mounts T0 itself, and installs its own tables.
    CHECK_FALSE(p.needs_home);
    CHECK_FALSE(p.restarts_klipper);
    CHECK(cal::calibrate_gcode(hw, 0) == "STEPPER_RESONANCE_FACTORY_CALIBRATE");

    // The status alias alone is not the routine.
    CHECK_FALSE(cal::resolve(printer_with({kPhaseStatus})).present());
}

TEST_CASE(
    "stepper resonance cal: Snapmaker's calibrate extra runs its native command, saving nothing",
    "[stepper_resonance_cal]") {
    // printer_v2.cfg: the tester plus [stepper_resonance_calibrate], whose
    // factory command is built in, not a gcode_macro.
    const PrinterDiscovery hw = printer_with({kTester, kPhaseStatus});
    const cal::Procedure p = cal::resolve(hw);
    REQUIRE(p.present());
    CHECK_FALSE(p.needs_home);
    CHECK_FALSE(p.restarts_klipper);
    CHECK(cal::calibrate_gcode(hw, 0) == "STEPPER_RESONANCE_FACTORY_CALIBRATE");
}

TEST_CASE("stepper resonance cal: the phase stepping toggle follows the printer's report",
          "[stepper_resonance_cal]") {
    const PrinterDiscovery hw = phase_stepping_printer();

    // Enabling needs installed tables, so an uncalibrated printer has no toggle.
    CHECK_FALSE(cal::compensation_toggle(hw).present());
    CHECK_FALSE(cal::compensation_toggle(hw, {true, false}).present());

    const auto saved_on = cal::compensation_toggle(hw, {true, true});
    REQUIRE(saved_on.present());
    CHECK(saved_on.enable_gcode == "PHASE_STEPPING_ENABLE");
    CHECK(saved_on.disable_gcode == "PHASE_STEPPING_DISABLE");
    CHECK(saved_on.restore_gcode == "PHASE_STEPPING_ENABLE");
    CHECK_FALSE(saved_on.applies_factory_values);

    const auto saved_off = cal::compensation_toggle(hw, {false, true});
    REQUIRE(saved_off.present());
    CHECK(saved_off.restore_gcode == "PHASE_STEPPING_DISABLE");
}

TEST_CASE("stepper resonance cal: the phase stepping report and saved switch",
          "[stepper_resonance_cal]") {
    const PrinterDiscovery hw = phase_stepping_printer();
    CHECK(cal::required_status_objects(hw) == std::vector<std::string>{kPhaseStatus});

    const json frame = {
        {kPhaseStatus,
         {{"state", "idle"}, {"error", ""}, {"auto_enable", false}, {"calibration_valid", true}}}};
    const auto report = cal::report_from_status(hw, frame);
    CHECK(report.saved_on == std::optional<bool>(false));
    CHECK(report.calibrated == std::optional<bool>(true));

    // A delta that leaves a field out says nothing about it.
    const auto delta = cal::report_from_status(hw, {{kPhaseStatus, {{"auto_enable", true}}}});
    CHECK(delta.saved_on == std::optional<bool>(true));
    CHECK_FALSE(delta.calibrated.has_value());
    CHECK_FALSE(cal::report_from_status(hw, {{"toolhead", json::object()}}).saved_on.has_value());

    CHECK(cal::saved_switch_gcode(hw, true) == "PHASE_STEPPING_AUTO_ENABLE ENABLE=1");
    CHECK(cal::saved_switch_gcode(hw, false) == "PHASE_STEPPING_AUTO_ENABLE ENABLE=0");

    // A printer without phase stepping subscribes nothing and reads nothing.
    const PrinterDiscovery other = printer_with({kTester, kFactoryMacro});
    CHECK(cal::required_status_objects(other).empty());
    CHECK_FALSE(cal::report_from_status(other, frame).calibrated.has_value());
    CHECK(cal::saved_switch_gcode(other, true).empty());
}
