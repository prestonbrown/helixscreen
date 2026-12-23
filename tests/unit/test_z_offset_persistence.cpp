// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_z_offset_persistence.cpp
 * @brief Tests for the firmware-persisted z-offset abstraction.
 *
 * Some firmware keeps the authoritative z-offset outside Klipper's gcode_move
 * and zeroes the live offset outside a print. helix::zoffset owns which
 * firmwares those are, what to subscribe, how to read the value, and how to turn
 * persistence on. Generic code asks these questions and never names a firmware,
 * so these tests are also the guard on that boundary: they exercise the
 * capability API, and reach a vendor only through a printer's macro list.
 */

#include "../test_helpers/config_test_access.h"
#include "config.h"
#include "printer_discovery.h"
#include "z_offset_persistence.h"

#include <algorithm>
#include <fstream>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::Config;
using helix::PrinterDiscovery;
using nlohmann::json;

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

// TEST_MIRROR_OK: contains() is a one-line assertion utility (vector membership), not logic
// under test
bool contains(const std::vector<std::string>& v, const std::string& s) {
    return std::find(v.begin(), v.end(), s) != v.end();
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

/// A printer whose objects list carries the given objects plus gcode macros.
PrinterDiscovery printer_with(std::initializer_list<const char*> objects_in,
                              std::initializer_list<const char*> macros) {
    json objects = json::array();
    objects.push_back("gcode_move");
    objects.push_back("toolhead");
    for (const char* o : objects_in) {
        objects.push_back(o);
    }
    for (const char* m : macros) {
        objects.push_back(std::string("gcode_macro ") + m);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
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

/// A save_variables frame shaped like QIDI's saved_variables.cfg.
json qidi_frame(const json& z_offset) {
    return json{{"save_variables", json{{"variables", json{{"z_offset", z_offset},
                                                           {"power_resume_z", 0.0},
                                                           {"was_interrupted", false}}}}}};
}

} // namespace

// Detection and the capability questions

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
        {"ZMOD", printer_with_macros({"SAVE_ZMOD_DATA"}), "ZMOD", "save_variables",
         "SAVE_ZMOD_DATA LOAD_ZOFFSET=1"},
        {"ZMOD, lower case", printer_with_macros({"save_zmod_data"}), "ZMOD", "save_variables",
         "SAVE_ZMOD_DATA LOAD_ZOFFSET=1"},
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

TEST_CASE("z-offset persistence: ZMOD wins over the others in detection and reading",
          "[zoffset][persistence][1401]") {
    json both = forge_x_objects();
    both.push_back("gcode_macro SAVE_ZMOD_DATA");
    PrinterDiscovery hw;
    hw.parse_objects(both);
    CHECK(helix::zoffset::persistence_provider_name(hw) == "ZMOD");
    CHECK(helix::zoffset::persistence_enable_gcode(hw) == "SAVE_ZMOD_DATA LOAD_ZOFFSET=1");
    CHECK(contains(helix::zoffset::required_status_objects(hw), "save_variables"));
    CHECK_FALSE(contains(helix::zoffset::required_status_objects(hw), "mod_params"));

    CHECK(helix::zoffset::persistence_provider_name(
              printer_with_macros({"SAVE_ZMOD_DATA", "_SET_GCODE_OFFSET"})) == "ZMOD");

    // ZMOD also wraps SET_GCODE_OFFSET: a store carrying both schemas reads as ZMOD's.
    const json frame = {
        {"save_variables",
         {{"variables", {{"gcode_offsets", {{"z", -0.20}}}, {"zoffset", {{"z", 9.99}}}}}}}};
    CHECK(helix::zoffset::read_persisted_offset_microns(frame) == -200);
}

TEST_CASE("z-offset persistence: only a Z-Mod head changer keeps the offset per head",
          "[zoffset][persistence][per_head]") {
    // Z-Mod on the Creator 5 sets the mounted head's offset absolutely at every
    // pickup and saves a Z_ADJUST against that head. Its probe-delta variable
    // feeds that pickup offset, so zeroing it would move the next head.
    PrinterDiscovery c5 =
        printer_with({"zmod_color", "gcode_button extruder_grab1"}, {"SAVE_ZMOD_DATA"});
    CHECK(helix::zoffset::firmware_applies_z_offset_per_head(c5));
    CHECK(helix::zoffset::stale_probe_delta_clear_gcode(c5).empty());

    // The AD5X Z-Mod publishes zmod_color too, with one head and no carriage buttons.
    CHECK_FALSE(helix::zoffset::firmware_applies_z_offset_per_head(
        printer_with({"zmod_color"}, {"SAVE_ZMOD_DATA"})));
    // The changer's objects without Z-Mod's offset storage, and another firmware's.
    CHECK_FALSE(helix::zoffset::firmware_applies_z_offset_per_head(
        printer_with({"zmod_color", "gcode_button extruder_grab1"}, {})));
    CHECK_FALSE(helix::zoffset::firmware_applies_z_offset_per_head(forge_x_printer()));
}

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

TEST_CASE("z-offset persistence: the enable is sent once, idle, to firmware that has it off",
          "[zoffset][persistence][1432]") {
    struct Row {
        bool needs, print_active, already_sent;
        std::optional<bool> firmware_on;
        bool send;
    };
    const Row rows[] = {
        {false, false, false, std::nullopt, false},
        {false, false, false, false, false},
        {true, false, false, std::nullopt, true}, // unknown is not an off, nor an on
        {true, false, false, false, true},
        {true, true, false, std::nullopt, false}, // never gcode into a running job
        {true, false, true, std::nullopt, false}, // a user who turned it back off stays off
        // The write is persistent firmware state and costs the slicer's per-print
        // Z_OFFSET / SKIP_ZOFFSET parameters.
        {true, false, false, true, false},
        {true, true, false, false, false},
        {true, false, true, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.needs, row.print_active, row.already_sent, tri(row.firmware_on));
        CHECK(helix::zoffset::should_enable_persistence(
                  row.needs, row.print_active, row.already_sent, row.firmware_on) == row.send);
    }
}

TEST_CASE("z-offset persistence: the firmware's enable flag reads on, off or unknown",
          "[zoffset][persistence][1432]") {
    const PrinterDiscovery zmod = printer_with_macros({"SAVE_ZMOD_DATA"});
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

// The Helper-Script row detects on the wrapper object, and wrapping SET_GCODE_OFFSET to log,
// clamp or fan out offsets is common. Only a frame that proves the store is absent relaxes
// the match: under-matching folds a real stored offset into the probe and stacks it every boot.
TEST_CASE("z-offset persistence: only a delivered store without the key refutes a provider",
          "[zoffset][persistence][1401][qidi][2234]") {
    auto variables = [](const json& v) { return json{{"save_variables", {{"variables", v}}}}; };
    const PrinterDiscovery helper = printer_with_macros({"SET_GCODE_OFFSET"});
    const PrinterDiscovery zmod = printer_with_macros({"SAVE_ZMOD_DATA"});
    const PrinterDiscovery forge = forge_x_printer();
    const PrinterDiscovery qidi = qidi_printer();
    const PrinterDiscovery wrapped_zmod =
        printer_with_macros({"SAVE_ZMOD_DATA", "SET_GCODE_OFFSET"});
    const PrinterDiscovery plain = printer_with_macros({"START_PRINT"});
    const json others = variables({{"lan_clients", 7}});
    struct Row {
        const char* name;
        const PrinterDiscovery& hw;
        json frame;
        bool refuted;
    };
    const Row rows[] = {
        {"wrapper, other variables only", helper, others, true},
        {"wrapper, empty store", helper, variables(json::object()), true},
        {"real install", helper, variables({{"zoffset", {{"z", -0.475}}}}), false},
        {"real install, siblings", helper,
         variables({{"lan_clients", 7}, {"zoffset", {{"z", -0.475}}}}), false},
        // The seeded placeholder and any other shape of the key count as installed.
        {"seeded placeholder", helper, variables({{"zoffset", {{"z", nullptr}}}}), false},
        {"empty object", helper, variables({{"zoffset", json::object()}}), false},
        {"null key", helper, variables({{"zoffset", nullptr}}), false},
        {"string key", helper, variables({{"zoffset", "-0.475"}}), false},
        {"delta without the store", helper, {{"gcode_move", {{"speed", 100.0}}}}, false},
        {"store without variables", helper, {{"save_variables", json::object()}}, false},
        {"variables not an object", helper, variables("nope"), false},
        {"null store", helper, {{"save_variables", nullptr}}, false},
        {"empty frame", helper, json::object(), false},
        {"null frame", helper, json(), false},
        {"ZMOD", zmod, others, false},
        {"ZMOD, empty store", zmod, variables(json::object()), false},
        {"ZMOD with a wrapper", wrapped_zmod, others, false},
        {"Forge-X", forge, others, false},
        {"Forge-X, empty store", forge, {{"mod_params", {{"variables", json::object()}}}}, false},
        {"no provider", plain, others, false},
        {"QIDI without z_offset", qidi, variables({{"power_resume_z", 0.0}}), true},
        {"QIDI with its store", qidi, qidi_frame(0), false},
        {"QIDI, store without variables", qidi, {{"save_variables", json::object()}}, false},
        {"QIDI, delta without the store", qidi, {{"gcode_move", json::object()}}, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(helix::zoffset::status_refutes_persistence(row.hw, row.frame) == row.refuted);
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
