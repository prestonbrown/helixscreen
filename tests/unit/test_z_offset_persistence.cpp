// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "printer_discovery.h"
#include "z_offset_calibration_approach.h"
#include "z_offset_persistence.h"

#include <algorithm>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AxisBounds;
using helix::Config;
using helix::PrinterDiscovery;
using helix::ProbeXYOffset;
using helix::ZOffsetCalibrationStrategy;
using helix::sensors::ProbeSensorType;
using nlohmann::json;
using namespace helix::zoffset_cal;

namespace {

/// A printer whose objects list carries the given gcode macros.
PrinterDiscovery printer_with_macros(std::initializer_list<const char*> macros) {
    json objects = json::array();
    objects.push_back("gcode_move");
    objects.push_back("toolhead");
    for (const char* m : macros) {
        objects.push_back(std::string("gcode_macro ") + m);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// The Forge-X objects an AD5M on Forge-X 1.4.1 lists, z-offset relevant part:
/// the mod_params plugin object, the mod's macros, and its SET_GCODE_OFFSET
/// wrapper. SET_MOD is a plugin command, so no `gcode_macro SET_MOD` appears.
json forge_x_objects() {
    return json::array({"gcode_move", "toolhead", "probe", "bed_mesh", "mod_params",
                        "gcode_macro LIST_MOD_PARAMS", "gcode_macro REMOVE_MOD",
                        "gcode_macro SKIP_MOD", "gcode_macro STOP_MOD", "gcode_macro START_MOD",
                        "gcode_macro SET_GCODE_OFFSET", "gcode_macro LOAD_GCODE_OFFSET"});
}

PrinterDiscovery forge_x_printer() {
    PrinterDiscovery hw;
    hw.parse_objects(forge_x_objects());
    return hw;
}

/// A ZMOD-shaped save_variables frame.
json zmod_frame(const json& gcode_offsets) {
    return json{{"save_variables", json{{"variables", json{{"gcode_offsets", gcode_offsets}}}}}};
}

/// A Forge-X-shaped mod_params frame.
json forge_x_frame(const json& z_offset) {
    return json{{"mod_params", json{{"variables", json{{"z_offset", z_offset}}}}}};
}

/// A ZMOD save_variables frame carrying the persistence flag.
json zmod_enable_frame(const json& load_zoffset) {
    return json{{"save_variables", json{{"variables", json{{"load_zoffset", load_zoffset}}}}}};
}

/// A Forge-X mod_params frame carrying the persistence flag.
json forge_x_enable_frame(const json& load_zoffset) {
    return json{{"mod_params", json{{"variables", json{{"load_zoffset", load_zoffset}}}}}};
}

/// Spell a tri-state answer so a case fits on one line and a failure names the
/// state it got instead of printing an opaque optional.
std::string tri(const std::optional<bool>& v) {
    if (!v.has_value()) {
        return "unknown";
    }
    return *v ? "on" : "off";
}

/// The Config singleton, pointed at a named printer so df() routes the record
/// to a stable per-printer key. The suite's isolation listener has already
/// pointed the singleton at the sandbox and blanked its document, so every test
/// starts from a fresh install with no settings.json on disk.
Config* fresh_config(const char* printer_id = "zoffset_test_printer") {
    Config* cfg = Config::get_instance();
    helix::ConfigTestAccess::active_printer_id(*cfg) = printer_id;
    return cfg;
}

/// Replace the live document with whatever save() actually wrote to disk. A
/// record that only reached memory does not survive this.
void reload_from_disk(Config* cfg) {
    const std::string path = cfg->get_path();
    INFO("reading back " << path);
    std::ifstream in(path);
    REQUIRE(in.good());
    json saved = json::parse(in, nullptr, /*allow_exceptions=*/false);
    REQUIRE_FALSE(saved.is_discarded());
    helix::ConfigTestAccess::data(*cfg) = saved;
}

/// A save_variables frame shaped like QIDI's saved_variables.cfg.
json qidi_frame(const json& z_offset) {
    return json{{"save_variables", json{{"variables", json{{"z_offset", z_offset},
                                                           {"power_resume_z", 0.0},
                                                           {"was_interrupted", false}}}}}};
}

AxisBounds bounds(float x_min, float x_max, float y_min, float y_max, float z_max = 300.0f) {
    AxisBounds b;
    b.x_min = x_min;
    b.x_max = x_max;
    b.y_min = y_min;
    b.y_max = y_max;
    b.z_min = 0.0f;
    b.z_max = z_max;
    b.has_x = true;
    b.has_y = true;
    b.has_z = true;
    return b;
}

} // namespace

// Tests for the firmware-persisted z-offset abstraction.
//
// Some firmware keeps the authoritative z-offset outside Klipper's gcode_move
// and zeroes the live offset outside a print. helix::zoffset owns which
// firmwares those are, what to subscribe, how to read the value, and how to turn
// persistence on. Generic code asks these questions and never names a firmware,
// so these tests are also the guard on that boundary: they exercise the
// capability API, and reach a vendor only through a printer's macro list.

// Reading the stored value

TEST_CASE("z-offset persistence: the stored offset reads as microns, or as no news",
          "[zoffset][persistence][1401][qidi][2234]") {
    auto variables = [](const json& v) { return json{{"save_variables", {{"variables", v}}}}; };
    auto helper = [&](const json& z) { return variables({{"zoffset", {{"z", z}}}}); };
    struct Row {
        const char* name;
        json frame;
        std::optional<int> microns;
    };
    const std::optional<int> none;
    const Row rows[] = {
        {"ZMOD", zmod_frame({{"z", -0.15}}), -150},
        {"a stored zero is a value", zmod_frame({{"z", 0.0}}), 0},
        // The store accumulates relative deltas, so it is rounded, not truncated.
        {"rounds down", zmod_frame({{"z", -0.1499999}}), -150},
        {"rounds up", zmod_frame({{"z", 0.0255}}), 26},
        {"sibling axes", zmod_frame({{"x", 0.1}, {"y", 0.2}, {"z", -0.075}}), -75},
        {"ZMOD before its first save", zmod_frame({{"z", nullptr}}), none},
        {"z as a string", zmod_frame({{"z", "-0.15"}}), none},
        {"gcode_offsets not an object", variables({{"gcode_offsets", -0.15}}), none},
        {"variables not an object", variables("nope"), none},
        {"someone else's variables", variables({{"bambufy_colors", 1}}), none},
        {"variables not delivered yet", {{"save_variables", json::object()}}, none},
        {"no schema object", {{"gcode_move", {{"z_offset", -0.15}}}}, none},
        {"empty frame", json::object(), none},
        {"null frame", json(), none},
        {"Forge-X", forge_x_frame(-0.15), -150},
        {"Forge-X zero", forge_x_frame(0.0), 0},
        {"Forge-X rounds", forge_x_frame(-0.1499999), -150},
        {"Forge-X without z_offset",
         {{"mod_params", {{"variables", {{"load_zoffset", 1}}}}}},
         none},
        {"Forge-X not written yet", forge_x_frame(nullptr), none},
        {"Forge-X string", forge_x_frame("-0.15"), none},
        {"Forge-X not delivered yet", {{"mod_params", json::object()}}, none},
        {"Helper-Script", helper(-0.475), -475},
        {"Helper-Script before its first save", helper(nullptr), none},
        {"QIDI", qidi_frame(-0.09), -90},
        {"QIDI zero", qidi_frame(0), 0},
        {"QIDI rounds", qidi_frame(0.0899999), 90},
        {"QIDI not set", qidi_frame(nullptr), none},
        // `z_offset` is a name a user macro might store anything under.
        {"z_offset without QIDI's store", variables({{"z_offset", -0.2}}), none},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::zoffset::read_persisted_offset_microns(row.frame) == row.microns);
    }
}

// The enable gate

TEST_CASE("z-offset persistence: the firmware's enable flag reads on, off or unknown",
          "[zoffset][persistence][1432]") {
    const PrinterDiscovery zmod = printer_with_macros({"SAVE_ZMOD_DATA", "_TEST_POINT"});
    const PrinterDiscovery forge = forge_x_printer();
    const PrinterDiscovery helper = printer_with_macros({"SET_GCODE_OFFSET"});
    const PrinterDiscovery plain = printer_with_macros({"START_PRINT", "END_PRINT"});
    // Both firmwares name the flag load_zoffset, in different status objects.
    const json both = {{"save_variables", {{"variables", {{"load_zoffset", 1}}}}},
                       {"mod_params", {{"variables", {{"load_zoffset", 0}}}}}};
    struct Row {
        const char* name;
        const PrinterDiscovery& hw;
        json frame;
        const char* state;
    };
    const Row rows[] = {
        {"ZMOD on", zmod, zmod_enable_frame(1), "on"},
        {"ZMOD off", zmod, zmod_enable_frame(0), "off"},
        // The key appears about ten seconds into a Klipper session.
        {"ZMOD key not there yet", zmod, zmod_frame({{"z", -0.2}}), "unknown"},
        {"ZMOD delta without the store", zmod, {{"gcode_move", {{"speed", 100.0}}}}, "unknown"},
        {"ZMOD store without variables", zmod, {{"save_variables", json::object()}}, "unknown"},
        {"empty frame", zmod, json::object(), "unknown"},
        {"null frame", zmod, json(), "unknown"},
        // The plugin serves an untouched param as an integer, a set one as a bool.
        {"Forge-X 0", forge, forge_x_enable_frame(0), "off"},
        {"Forge-X 1", forge, forge_x_enable_frame(1), "on"},
        {"Forge-X false", forge, forge_x_enable_frame(false), "off"},
        {"Forge-X true", forge, forge_x_enable_frame(true), "on"},
        {"Forge-X string", forge, forge_x_enable_frame("1"), "unknown"},
        {"Forge-X null", forge, forge_x_enable_frame(nullptr), "unknown"},
        {"Forge-X without the flag", forge, forge_x_frame(-0.15), "unknown"},
        {"Forge-X store without variables", forge, {{"mod_params", json::object()}}, "unknown"},
        {"Forge-X delta without the store", forge, {{"gcode_move", json::object()}}, "unknown"},
        {"ZMOD reads its own flag", zmod, both, "on"},
        {"Forge-X reads its own flag", forge, both, "off"},
        {"Helper-Script has no setting", helper, zmod_enable_frame(1), "unknown"},
        {"no provider, ZMOD frame", plain, zmod_enable_frame(1), "unknown"},
        {"no provider, Forge-X frame", plain, forge_x_enable_frame(1), "unknown"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(tri(helix::zoffset::persistence_already_enabled(row.hw, row.frame)) == row.state);
    }
}

// Claiming the one-shot enable

TEST_CASE("z-offset persistence: the enable is claimed once per printer and survives a restart",
          "[zoffset][persistence][1432]") {
    using helix::zoffset::release_persistence_enable;
    Config* cfg = fresh_config("printer_a");
    const PrinterDiscovery hw = forge_x_printer();
    const json off = forge_x_enable_frame(0);
    const json on = forge_x_enable_frame(true);
    auto claim = [&](const json* status, bool print_active = false) {
        return helix::zoffset::claim_persistence_enable(cfg, hw, status, print_active);
    };

    release_persistence_enable(cfg); // nothing claimed yet
    // Neither a running job nor a firmware that already agrees spends the one send.
    CHECK_FALSE(claim(&off, /*print_active=*/true));
    CHECK_FALSE(claim(&on));
    CHECK(claim(&off));
    CHECK_FALSE(claim(&off));
    // A claim held only in memory would send the command again at the next launch.
    reload_from_disk(cfg);
    CHECK_FALSE(claim(&off));
    // A send that never landed gives the claim back, on disk too.
    release_persistence_enable(cfg);
    reload_from_disk(cfg);
    CHECK(claim(&off));
    release_persistence_enable(cfg);
    release_persistence_enable(cfg);
    CHECK(claim(&off));
    CHECK_FALSE(claim(&off));

    // Another printer is owed its own send, and a discovery with no frame still sends.
    helix::ConfigTestAccess::active_printer_id(*cfg) = "printer_b";
    CHECK(claim(nullptr));
    CHECK_FALSE(claim(nullptr));
}

TEST_CASE("z-offset persistence: a printer with nothing to switch on never claims",
          "[zoffset][persistence][1432]") {
    using helix::zoffset::claim_persistence_enable;
    Config* cfg = fresh_config();
    const json status = forge_x_enable_frame(0);
    for (const auto& hw : {printer_with_macros({"START_PRINT", "END_PRINT"}),
                           printer_with_macros({"SET_GCODE_OFFSET"})}) { // Helper-Script
        CHECK_FALSE(claim_persistence_enable(cfg, hw, &status, /*print_active=*/false));
    }
    CHECK_FALSE(claim_persistence_enable(nullptr, forge_x_printer(), &status,
                                         /*print_active=*/false));
}

TEST_CASE("Z-offset approach: homes if needed, then puts the reading point over the plate center",
          "[zoffset_center]") {
    using R = ReadingPoint;
    struct Row {
        const char* name;
        bool homed;
        AxisBounds plate, travel;
        std::optional<ProbeXYOffset> offset;
        R point;
        const char* gcode;
    };
    // A 350mm plate in travel that runs past it on the right.
    const AxisBounds plate = bounds(0.0f, 350.0f, 0.0f, 350.0f);
    const AxisBounds travel = bounds(-2.0f, 360.0f, -2.0f, 352.0f);
    const ProbeXYOffset probe{-40.0, -10.0};
    const char* center = "G90\nG1 Z5.0 F600\nG1 X175.0 Y175.0 F6000\n";
    const Row rows[] = {
        {"homed", true, plate, travel, std::nullopt, R::Nozzle, center},
        {"unhomed", false, plate, travel, std::nullopt, R::Nozzle,
         "G28\nG90\nG1 Z5.0 F600\nG1 X175.0 Y175.0 F6000\n"},
        {"plate center, not travel center", true, bounds(20.0f, 220.0f, 10.0f, 210.0f), travel,
         std::nullopt, R::Nozzle, "G90\nG1 Z5.0 F600\nG1 X120.0 Y110.0 F6000\n"},
        // probe = nozzle + offset, so the nozzle sits at center - offset.
        {"probe reading", true, plate, travel, probe, R::Probe,
         "G90\nG1 Z5.0 F600\nG1 X215.0 Y185.0 F6000\n"},
        {"nozzle reading ignores the offset", true, plate, travel, probe, R::Nozzle, center},
        {"unknown probe offset", true, plate, travel, std::nullopt, R::Probe, center},
        {"clamped inside travel", true, bounds(0.0f, 220.0f, 0.0f, 220.0f),
         bounds(0.0f, 230.0f, 0.0f, 230.0f), ProbeXYOffset{-150.0, 200.0}, R::Probe,
         "G90\nG1 Z5.0 F600\nG1 X230.0 Y0.0 F6000\n"},
        {"short Z axis", true, plate, bounds(0.0f, 350.0f, 0.0f, 350.0f, 3.0f), std::nullopt,
         R::Nozzle, "G90\nG1 Z2.9 F600\nG1 X175.0 Y175.0 F6000\n"},
        {"unknown plate, homed", true, {}, {}, std::nullopt, R::Nozzle, ""},
        {"unknown plate, unhomed", false, {}, {}, std::nullopt, R::Nozzle, "G28\n"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        ApproachInputs in;
        in.all_homed = row.homed;
        in.plate = row.plate;
        in.gcode_travel = row.travel;
        in.probe_offset = row.offset;
        in.point = row.point;
        const auto a = calibration_approach(in);
        CHECK(a.gcode == row.gcode);
        CHECK(a.nozzle.has_value() == row.plate.has_x);
        // The edge margin is below the G-code's one decimal.
        if (row.travel.has_x && a.nozzle) {
            CHECK(*a.nozzle->x <= row.travel.x_max - 0.01);
            CHECK(*a.nozzle->y >= row.travel.y_min + 0.01);
        }
    }
}

TEST_CASE("Z-offset calibration command: strategy and probe pick the command and reading point",
          "[zoffset_center]") {
    const auto check = [](ZOffsetCalibrationStrategy strategy, ProbeSensorType type,
                          const std::string& gcode, ReadingPoint point,
                          const std::string& chip = "btt") {
        const auto cmd = calibration_command(strategy, type, chip);
        CHECK(cmd.gcode == gcode);
        CHECK(cmd.point == point);
    };
    using S = ZOffsetCalibrationStrategy;
    check(S::PROBE_CALIBRATE, ProbeSensorType::STANDARD, "PROBE_CALIBRATE", ReadingPoint::Probe);
    check(S::PROBE_CALIBRATE, ProbeSensorType::BLTOUCH, "PROBE_CALIBRATE", ReadingPoint::Probe);
    check(S::PROBE_CALIBRATE, ProbeSensorType::CARTOGRAPHER, "CARTOGRAPHER_SCAN_CALIBRATE",
          ReadingPoint::Nozzle);
    check(S::PROBE_CALIBRATE, ProbeSensorType::BEACON, "BEACON_CALIBRATE", ReadingPoint::Nozzle);
    check(S::PROBE_CALIBRATE, ProbeSensorType::EDDY_CURRENT,
          "PROBE_EDDY_CURRENT_CALIBRATE CHIP=btt_eddy", ReadingPoint::Nozzle, "btt_eddy");
    check(S::PROBE_CALIBRATE, ProbeSensorType::EDDY_NG, "", ReadingPoint::Nozzle);
    // One staged from another client is not ours to save; its own setup's items are.
    CHECK(stages_unreadable_z_offset({{"probe_eddy_ng btt", {{"z_offset", "1"}}}}));
    CHECK_FALSE(stages_unreadable_z_offset({{"probe_eddy_ng btt", {{"tap_adjust_z", "1"}}}}));
    check(S::ENDSTOP, ProbeSensorType::EDDY_CURRENT, "Z_ENDSTOP_CALIBRATE", ReadingPoint::Nozzle);
    check(S::ENDSTOP, ProbeSensorType::BLTOUCH, "Z_ENDSTOP_CALIBRATE", ReadingPoint::Nozzle);
    check(S::FIRMWARE_MANAGED, ProbeSensorType::STANDARD, "", ReadingPoint::Nozzle);
}

namespace {

// TEST_MIRROR_OK: contains() is a one-line assertion utility (vector membership), not logic
// under test
bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
}

/// A QIDI Q2's z-offset relevant objects: save_variables and the two macros
/// its PRINT_START / PRINT_END call.
PrinterDiscovery qidi_printer() {
    PrinterDiscovery hw;
    hw.parse_objects(json::array({"gcode_move", "toolhead", "save_variables", "bed_mesh",
                                  "gcode_macro PRINT_START", "gcode_macro PRINT_END",
                                  "gcode_macro save_zoffset", "gcode_macro set_zoffset"}));
    return hw;
}

} // namespace

TEST_CASE("z-offset persistence: each firmware is known by its macros or objects",
          "[zoffset][persistence][1401][qidi][2234]") {
    struct Row {
        const char* name;
        PrinterDiscovery hw;
        const char* provider;  // "" for a printer whose live offset is the truth
        const char* subscribe; // the status object holding the store
        const char* enable;
        const char* idle_store = "";
        std::optional<int> idle_limit = std::nullopt;
    };
    const Row rows[] = {
        {"plain", printer_with_macros({"START_PRINT", "END_PRINT"}), "", "", ""},
        {"ZMOD", printer_with_macros({"SAVE_ZMOD_DATA", "_TEST_POINT"}), "ZMOD", "save_variables",
         "SAVE_ZMOD_DATA LOAD_ZOFFSET=1"},
        {"ZMOD's save macro alone", printer_with_macros({"SAVE_ZMOD_DATA"}), "", "", ""},
        {"ZMOD, lower case", printer_with_macros({"save_zmod_data", "_test_point"}), "ZMOD",
         "save_variables", "SAVE_ZMOD_DATA LOAD_ZOFFSET=1"},
        // Forge-X wraps SET_GCODE_OFFSET too, which must not read as Helper-Script.
        {"Forge-X", forge_x_printer(), "Forge-X", "mod_params",
         "SET_MOD PARAM=\"load_zoffset\" VALUE=1"},
        {"macros named like Forge-X's commands", printer_with_macros({"SET_MOD", "SET_MOD_PARAM"}),
         "", "", ""},
        // Shadowing a builtin requires rename_existing, so the object is the wrapper.
        {"Helper-Script", printer_with_macros({"SET_GCODE_OFFSET"}), "Helper-Script",
         "save_variables", ""},
        // QIDI stores at print end, only below 0.5mm, so an idle adjustment needs the save.
        {"QIDI", qidi_printer(), "QIDI", "save_variables", "", "SAVE_ZOFFSET", 500},
        {"QIDI's save macro alone", printer_with_macros({"SAVE_ZOFFSET"}), "", "", ""},
        {"QIDI's set macro alone", printer_with_macros({"SET_ZOFFSET"}), "", "", ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const std::string provider = row.provider;
        CHECK(helix::zoffset::persistence_provider_name(row.hw) == provider);
        CHECK(helix::zoffset::firmware_persists_z_offset(row.hw) == !provider.empty());
        const auto objects = helix::zoffset::required_status_objects(row.hw);
        CHECK(objects.empty() == provider.empty());
        if (!provider.empty()) {
            CHECK(contains(objects, row.subscribe));
        }
        CHECK(helix::zoffset::persistence_enable_gcode(row.hw) == row.enable);
        CHECK(helix::zoffset::idle_store_gcode(row.hw) == row.idle_store);
        CHECK(helix::zoffset::idle_store_limit_microns(row.hw) == row.idle_limit);
        // Only ZMOD has a stale probe-delta variable to clear.
        if (provider != "ZMOD") {
            CHECK(helix::zoffset::stale_probe_delta_clear_gcode(row.hw).empty());
        }
    }
}

TEST_CASE("Z-offset tool gate: another tool than the probe's reference asks, or is refused",
          "[zoffset_cal][reference_tool]") {
    using S = ZOffsetCalibrationStrategy;
    using G = ToolGate;
    struct Row {
        S strategy;
        std::optional<int> reference;
        int active;
        bool required; // the probe rides the reference tool's head
        G gate;
    };
    const Row rows[] = {
        {S::PROBE_CALIBRATE, 0, 0, false, G::Proceed},
        {S::PROBE_CALIBRATE, 0, 2, false, G::ConfirmFirst},
        {S::ENDSTOP, 0, 1, false, G::ConfirmFirst},
        {S::PROBE_CALIBRATE, 0, -1, false, G::ConfirmFirst}, // unknown tool
        {S::PROBE_CALIBRATE, std::nullopt, -1, false, G::Proceed},
        {S::PROBE_CALIBRATE, std::nullopt, 3, false, G::Proceed},
        // A firmware-managed printer runs no calibrate command of ours.
        {S::FIRMWARE_MANAGED, 0, 2, false, G::Proceed},
        {S::PROBE_CALIBRATE, 0, 0, true, G::Proceed},
        {S::PROBE_CALIBRATE, 0, 1, true, G::Refuse},
        {S::PROBE_CALIBRATE, 0, -1, true, G::Refuse},
        {S::FIRMWARE_MANAGED, 0, 1, true, G::Proceed},
    };
    for (const auto& row : rows) {
        CAPTURE(static_cast<int>(row.strategy), row.reference.value_or(-1), row.active,
                row.required);
        CHECK(reference_tool_gate(row.strategy, row.reference, row.active, row.required) ==
              row.gate);
    }
}
