// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "printer_discovery.h"
#include "resonance_console.h"
#include "stepper_resonance_calibration.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
namespace cal = helix::stepper_resonance_cal;
using namespace helix::calibration;

// The stepper resonance ("Vertical Artifact Compensation") procedure
//        table: which routine a printer gets, and the gcode it sends.

namespace {

PrinterDiscovery printer_with(const std::vector<const char*>& extra) {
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

TEST_CASE("stepper resonance cal: a printer's objects pick its routine",
          "[stepper_resonance_cal]") {
    constexpr const char* kStock = "STEPPER_RESONANCE_FACTORY_CALIBRATE";
    const std::string stock_saved = std::string(kStock) + "\nSAVE_CONFIG";
    constexpr const char* kSearch = "STEPPER_RESONANCE_SEARCH_CALIBRATE STEPPER=stepper_x\n"
                                    "STEPPER_RESONANCE_SEARCH_CALIBRATE STEPPER=stepper_y\n"
                                    "SAVE_CONFIG";
    struct Row {
        const char* what;
        std::vector<const char*> objects;
        std::string tool1;   ///< gcode for tool 1; empty: no routine
        std::string no_tool; ///< gcode with no tool named
        bool per_tool, needs_home, restarts;
    };
    const Row rows[] = {
        // A per-tool routine needs a tool.
        {"the CALIBRATE_VFA wrapper", {kWrapperMacro}, "CALIBRATE_VFA T=1", "", true, true, true},
        {"the wrapper outranks the extra it drives",
         {kTester, kFactoryMacro, kWrapperMacro},
         "CALIBRATE_VFA T=1",
         "",
         true,
         true,
         true},
        {"the extra with the stock macro",
         {kTester, kFactoryMacro},
         stock_saved,
         stock_saved,
         false,
         true,
         true},
        {"the extra alone searches each XY motor", {kTester}, kSearch, kSearch, false, true, true},
        // OpenCreator's wrapper refuses unless every head is docked, homes, parks and saves.
        {"VFA_COMPENSATION outranks the extra it wraps",
         {kTester, kFactoryMacro, kCompensationMacro},
         "VFA_COMPENSATION",
         "VFA_COMPENSATION",
         false,
         false,
         true},
        // A same-named macro on a printer without the extra is somebody else's.
        {"VFA_COMPENSATION without the extra", {kCompensationMacro}, "", "", false, false, false},
        // The macro's search command comes from the extra.
        {"the stock macro alone", {kFactoryMacro}, "", "", false, false, false},
        {"nothing", {}, "", "", false, false, false},
        // The command homes and mounts T0 itself, and installs its own tables.
        {"phase stepping",
         {"phase_stepping stepper_x", "phase_stepping stepper_y", kPhaseCalibrate, kPhaseStatus},
         kStock,
         kStock,
         false,
         false,
         false},
        {"the status alias alone", {kPhaseStatus}, "", "", false, false, false},
        // Snapmaker's printer_v2.cfg: the factory command is built in, not a gcode_macro.
        {"Snapmaker's calibrate extra",
         {kTester, kPhaseStatus},
         kStock,
         kStock,
         false,
         false,
         false},
    };
    for (const Row& r : rows) {
        INFO(r.what);
        const PrinterDiscovery hw = printer_with(r.objects);
        const cal::Procedure p = cal::resolve(hw);
        CHECK(p.present() == !r.tool1.empty());
        CHECK(p.per_tool == r.per_tool);
        CHECK(p.needs_home == r.needs_home);
        CHECK(p.restarts_klipper == r.restarts);
        CHECK(std::string(p.name).empty() == r.tool1.empty());
        CHECK(cal::calibrate_gcode(hw, 1) == r.tool1);
        CHECK(cal::calibrate_gcode(hw, -1) == r.no_tool);
    }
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

TEST_CASE("testing-frequency lines parse", "[resonance_console]") {
    CHECK(parse_testing_frequency("Testing frequency 74 Hz") == Catch::Approx(74.0f));
    CHECK(parse_testing_frequency("// Testing frequency 5 Hz") == Catch::Approx(5.0f));
    CHECK_FALSE(parse_testing_frequency("Wait for calculations..").has_value());
}

TEST_CASE("resonance_tester config: numbers, strings, missing keys", "[resonance_console]") {
    auto cfg = parse_resonance_tester_config(nlohmann::json::parse(
        R"({"resonance_tester": {"min_freq": 1, "max_freq": "100", "hz_per_sec": 2}})"));
    CHECK(cfg.from_printer);
    CHECK(cfg.min_freq == Catch::Approx(1.0f));
    CHECK(cfg.max_freq == Catch::Approx(100.0f));
    CHECK(cfg.hz_per_sec == Catch::Approx(2.0f));
    CHECK(cfg.sweep_seconds() == Catch::Approx(49.5f));

    auto none = parse_resonance_tester_config(nlohmann::json::object());
    CHECK_FALSE(none.from_printer);
    CHECK(none.sweep_seconds() == Catch::Approx(130.0f));
}

TEST_CASE("resonance_tester config reads the first probe point", "[resonance_console][settle]") {
    const auto parse = [](const char* text) {
        return parse_resonance_tester_config(nlohmann::json::parse(text));
    };

    SECTION("configfile's nested array") {
        auto cfg = parse(R"({"resonance_tester": {"probe_points": [[175.0, 175.0, 20.0]]}})");
        REQUIRE(cfg.probe_point.has_value());
        CHECK((*cfg.probe_point)[0] == Catch::Approx(175.0f));
        CHECK((*cfg.probe_point)[1] == Catch::Approx(175.0f));
        CHECK((*cfg.probe_point)[2] == Catch::Approx(20.0f));
    }
    SECTION("a string, first line only") {
        auto cfg = parse(R"({"resonance_tester": {"probe_points": "175, 175, 20\n10, 10, 5"}})");
        REQUIRE(cfg.probe_point.has_value());
        CHECK((*cfg.probe_point)[0] == Catch::Approx(175.0f));
        CHECK((*cfg.probe_point)[1] == Catch::Approx(175.0f));
        CHECK((*cfg.probe_point)[2] == Catch::Approx(20.0f));
    }
    SECTION("two coordinates are not a point, and keep the range") {
        auto cfg = parse(R"({"resonance_tester": {"probe_points": [[1, 2]], "max_freq": 100}})");
        CHECK_FALSE(cfg.probe_point.has_value());
        CHECK(cfg.from_printer);
        CHECK(cfg.max_freq == Catch::Approx(100.0f));
    }
    SECTION("an unparseable string") {
        auto cfg = parse(R"({"resonance_tester": {"probe_points": "abc"}})");
        CHECK_FALSE(cfg.probe_point.has_value());
        CHECK(cfg.from_printer);
    }
    SECTION("absent") {
        auto cfg = parse(R"({"resonance_tester": {"min_freq": 5}})");
        CHECK_FALSE(cfg.probe_point.has_value());
        CHECK(cfg.from_printer);
    }
}
