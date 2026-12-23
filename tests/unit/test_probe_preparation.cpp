// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_discovery.h"
#include "probe_preparation.h"

#include <string>
#include <unordered_set>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::probe_prep::Operation;
using helix::probe_prep::Preparation;
using helix::probe_prep::resolve_from_rules;
using json = nlohmann::json;

namespace {

/// The rule we intend to ship for ZMOD, verbatim in shape.
json zmod_rule(const char* id = "zmod_tare", const char* macro = "LOAD_CELL_TARE") {
    return json{
        {"id", id},
        {"when",
         json::array({json{{"type", "macro_match"}, {"field", "macros"}, {"pattern", macro}}})},
        {"operations",
         json::array({"screws_tilt", "bed_mesh", "probe_accuracy", "z_offset_calibrate"})},
        {"gcode", json::array({macro})},
        {"label", "Zeroing load cell"},
        {"timeout_s", 60},
        {"reason", "load-cell zero drifts with bed screws"},
    };
}

const std::unordered_set<std::string> kZmodMacros = {"LOAD_CELL_TARE", "BED_LEVEL_SCREWS_TUNE",
                                                     "SCREWS_TILT_CALCULATE"};
const std::unordered_set<std::string> kStockMacros = {"SCREWS_TILT_CALCULATE", "G28"};

} // namespace

TEST_CASE("Operations and every when entry gate which probes get prepared",
          "[calibration][probe_prep]") {
    json mesh_only = zmod_rule();
    mesh_only["operations"] = json::array({"bed_mesh"});
    json two_macros = zmod_rule();
    two_macros["when"].push_back(
        json{{"type", "macro_match"}, {"field", "macros"}, {"pattern", "SOME_OTHER_MACRO"}});
    std::unordered_set<std::string> both = kZmodMacros;
    both.insert("SOME_OTHER_MACRO");

    struct Row {
        const char* name;
        json rule;
        std::unordered_set<std::string> macros;
        Operation op;
        bool fires;
    };
    const Row rows[] = {
        {"listed operation", mesh_only, kZmodMacros, Operation::BedMesh, true},
        {"unlisted: screws tilt", mesh_only, kZmodMacros, Operation::ScrewsTilt, false},
        {"unlisted: probe accuracy", mesh_only, kZmodMacros, Operation::ProbeAccuracy, false},
        {"one when entry of two", two_macros, kZmodMacros, Operation::ScrewsTilt, false},
        {"both when entries", two_macros, both, Operation::ScrewsTilt, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(resolve_from_rules(json::array({row.rule}), row.macros, {}, row.op).empty() !=
              row.fires);
    }
}

/**
 * The rename case that drove the design: ship a rule per macro name and let the
 * predicate act as the version detector. Both rules ship; the printer selects.
 */
TEST_CASE("First matching rule wins, so a rename ships as a second rule",
          "[calibration][probe_prep]") {
    const json rules = json::array({
        zmod_rule("zmod_tare_v2", "LOAD_CELL_ZERO"),
        zmod_rule("zmod_tare_v1", "LOAD_CELL_TARE"),
    });

    SECTION("new firmware picks the new name") {
        const Preparation p =
            resolve_from_rules(rules, {"LOAD_CELL_ZERO"}, {}, Operation::ScrewsTilt);
        REQUIRE(p.rule_id == "zmod_tare_v2");
        REQUIRE(p.gcode == "LOAD_CELL_ZERO");
    }
    SECTION("old firmware picks the old name") {
        const Preparation p = resolve_from_rules(rules, kZmodMacros, {}, Operation::ScrewsTilt);
        REQUIRE(p.rule_id == "zmod_tare_v1");
        REQUIRE(p.gcode == "LOAD_CELL_TARE");
    }
    SECTION("neither present - nothing is sent") {
        REQUIRE(resolve_from_rules(rules, kStockMacros, {}, Operation::ScrewsTilt).empty());
    }
}

TEST_CASE("gcode accepts a bare string or an array", "[calibration][probe_prep]") {
    SECTION("string form") {
        json rule = zmod_rule();
        rule["gcode"] = "LOAD_CELL_TARE";
        REQUIRE(
            resolve_from_rules(json::array({rule}), kZmodMacros, {}, Operation::ScrewsTilt).gcode ==
            "LOAD_CELL_TARE");
    }
    SECTION("multi-command array joins with newlines") {
        json rule = zmod_rule();
        rule["gcode"] = json::array({"M104 S130", "M140 S80", "LOAD_CELL_TARE"});
        REQUIRE(
            resolve_from_rules(json::array({rule}), kZmodMacros, {}, Operation::ScrewsTilt).gcode ==
            "M104 S130\nM140 S80\nLOAD_CELL_TARE");
    }
}

/**
 * Fail-closed is the whole safety story here: these rules execute motion and
 * heating on someone's printer. An unrecognised predicate must never be read as
 * "no objection".
 */
TEST_CASE("Absent, unreadable or disabled rules send nothing", "[calibration][probe_prep]") {
    const json unknown{{"type", "phase_of_moon"}, {"pattern", "waxing"}};
    json only_unknown = zmod_rule();
    only_unknown["when"] = json::array({unknown});
    json known_and_unknown = zmod_rule();
    known_and_unknown["when"].push_back(unknown);
    json no_when = zmod_rule();
    no_when.erase("when");
    json disabled = zmod_rule(); // as a drop-in does it
    disabled["enabled"] = false;

    struct Row {
        const char* name;
        json rules;
    };
    const Row rows[] = {
        {"empty array", json::array()},
        {"key absent from the database", json()},
        {"wrong type entirely", json("nonsense")},
        {"unknown predicate", json::array({only_unknown})},
        {"known predicate beside an unknown one", json::array({known_and_unknown})},
        {"no when clause", json::array({no_when})},
        {"disabled", json::array({disabled})},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(resolve_from_rules(row.rules, kZmodMacros, {}, Operation::ScrewsTilt).empty());
    }
}

TEST_CASE("Malformed rules are skipped without taking the list down", "[calibration][probe_prep]") {
    // A throw here would cost the whole database, the way a bad "version" field
    // once took out printer detection entirely.
    const json rules = json::array({
        json("not even an object"),
        json{{"id", "no_gcode"},
             {"when", json::array({json{{"type", "macro_match"}, {"pattern", "LOAD_CELL_TARE"}}})},
             {"operations", json::array({"screws_tilt"})}},
        json{{"id", "gcode_wrong_type"},
             {"when", json::array({json{{"type", "macro_match"}, {"pattern", "LOAD_CELL_TARE"}}})},
             {"operations", json::array({"screws_tilt"})},
             {"gcode", 42}},
        zmod_rule("good_rule"),
    });

    Preparation p;
    REQUIRE_NOTHROW(p = resolve_from_rules(rules, kZmodMacros, {}, Operation::ScrewsTilt));
    REQUIRE(p.rule_id == "good_rule");
}

TEST_CASE("Non-string entries in a rule's lists are ignored, not fatal",
          "[calibration][probe_prep]") {
    json rule = zmod_rule();
    rule["operations"] = json::array({7, nullptr, "bed_mesh"});
    rule["skip_if_macro_in"] = json::array({5, "OTHER_MACRO"});
    const json rules = json::array({rule});

    CHECK(resolve_from_rules(rules, kZmodMacros, {}, Operation::BedMesh).rule_id == "zmod_tare");
    CHECK(resolve_from_rules(rules, kZmodMacros, {}, Operation::ScrewsTilt).empty());
    CHECK(resolve_from_rules(rules, kZmodMacros, {}, Operation::BedMesh, "other_macro").empty());
    CHECK_FALSE(resolve_from_rules(rules, kZmodMacros, {}, Operation::BedMesh, "5").empty());

    json bad_line = zmod_rule("bad_line");
    bad_line["gcode"] = json::array({"LOAD_CELL_TARE", 3});
    CHECK(resolve_from_rules(json::array({bad_line}), kZmodMacros, {}, Operation::ScrewsTilt)
              .empty());
}

/**
 * skip_if_macro_in: BED_LEVEL_SCREWS_TUNE already tares, and taring twice stops being harmless
 * the moment a rule grows a heat step. object_exists keys a rule off the module object, for a
 * command that is no gcode_macro.
 */
TEST_CASE("A rule stands down for a self-preparing macro, and can key off a module object",
          "[1529][calibration][probe_prep]") {
    json skipping = zmod_rule("skipping");
    skipping["skip_if_macro_in"] = json::array({"BED_LEVEL_SCREWS_TUNE"});
    json by_object = zmod_rule("by_object");
    by_object["when"] = json::array({json{
        {"type", "object_exists"}, {"field", "printer_objects"}, {"pattern", "load_cell_probe"}}});
    json anchored = zmod_rule("anchored");
    anchored["when"] = json::array({json{{"type", "object_exists"}, {"pattern", "^box$"}}});

    struct Row {
        const char* name;
        json rule;
        std::unordered_set<std::string> macros;
        std::vector<std::string> objects;
        Operation op;
        const char* command;
        bool fires;
    };
    const auto tilt = Operation::ScrewsTilt;
    const Row rows[] = {
        {"bare command", skipping, kZmodMacros, {}, tilt, "SCREWS_TILT_CALCULATE", true},
        {"self-preparing macro", skipping, kZmodMacros, {}, tilt, "BED_LEVEL_SCREWS_TUNE", false},
        {"any case", skipping, kZmodMacros, {}, tilt, "bed_level_screws_tune", false},
        {"another operation", skipping, kZmodMacros, {}, Operation::BedMesh, "", true},
        {"object present", by_object, kStockMacros, {"load_cell_probe"}, tilt, "", true},
        {"object absent", by_object, kStockMacros, {"toolhead"}, tilt, "", false},
        {"object in any case", by_object, kStockMacros, {"LOAD_CELL_PROBE"}, tilt, "", true},
        {"anchored, longer name",
         anchored,
         kStockMacros,
         {"gcode_macro BOX_UNLOAD"},
         tilt,
         "",
         false},
        {"anchored, whole name", anchored, kStockMacros, {"box"}, tilt, "", true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const Preparation p = resolve_from_rules(json::array({row.rule}), row.macros, row.objects,
                                                 row.op, row.command);
        CHECK(p.empty() != row.fires);
        if (row.fires) {
            CHECK(p.gcode == "LOAD_CELL_TARE");
        }
    }
}

/**
 * The shipped rules, as data. On COSMOS the load_cell module registers
 * LOAD_CELL_TARE as a command - never a gcode_macro - so macro_match cannot see
 * it and the ZMOD rule is dead data there. The COSMOS rule keys off the
 * load_cell_probe object together with COSMOS's own _COSMOS_SETTINGS macro, so a
 * load cell on any other firmware is not sent a command it may not define.
 * First-match-wins keeps the macro path authoritative when a printer exposes both.
 */
TEST_CASE("Shipped rules: COSMOS tares via its object, the ZMOD via its macro",
          "[1529][calibration][probe_prep]") {
    const json rules = helix::probe_prep::database_rules();
    REQUIRE(rules.is_array());
    REQUIRE(rules.size() >= 2);

    const std::unordered_set<std::string> cosmos = {"_COSMOS_SETTINGS", "SCREWS_TILT_CALCULATE",
                                                    "G28"};
    const std::unordered_set<std::string> other = {"SCREWS_TILT_CALCULATE", "G28"};
    std::unordered_set<std::string> zmod = cosmos;
    zmod.insert("LOAD_CELL_TARE");
    const std::vector<std::string> load_cell = {"load_cell_probe", "toolhead"};

    struct Row {
        const char* name;
        std::unordered_set<std::string> macros;
        std::vector<std::string> objects;
        Operation op;
        const char* rule_id; ///< "" = nothing is sent
    };
    const char* const tare = "cosmos_load_cell_tare";
    const Row rows[] = {
        {"COSMOS probe accuracy", cosmos, load_cell, Operation::ProbeAccuracy, tare},
        {"COSMOS z-offset", cosmos, load_cell, Operation::ZOffsetCalibrate, tare},
        // Only a self-preparing shipped sequence skips it, and that never reaches the rules.
        {"COSMOS screws tilt", cosmos, load_cell, Operation::ScrewsTilt, tare},
        // COSMOS's BED_MESH_CALIBRATE tares the load cell itself.
        {"COSMOS bed mesh", cosmos, load_cell, Operation::BedMesh, ""},
        {"no _COSMOS_SETTINGS, accuracy", other, load_cell, Operation::ProbeAccuracy, ""},
        {"no _COSMOS_SETTINGS, z-offset", other, load_cell, Operation::ZOffsetCalibrate, ""},
        {"no load_cell_probe", cosmos, {"toolhead"}, Operation::ProbeAccuracy, ""},
        {"ZMOD: the macro rule fires first", zmod, load_cell, Operation::ProbeAccuracy,
         "zmod_load_cell_tare"},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const Preparation p = resolve_from_rules(rules, row.macros, row.objects, row.op);
        CHECK(p.rule_id == row.rule_id);
        CHECK(p.gcode == (p.rule_id.empty() ? "" : "LOAD_CELL_TARE"));
    }
}

TEST_CASE("resolve() hands the discovered objects and macros to the rules",
          "[1529][calibration][probe_prep]") {
    helix::PrinterDiscovery hw;
    hw.parse_objects(json::array({"load_cell_probe", "gcode_macro _COSMOS_SETTINGS"}));

    const Preparation p = helix::probe_prep::resolve(hw, Operation::ProbeAccuracy);
    REQUIRE(p.rule_id == "cosmos_load_cell_tare");
}
