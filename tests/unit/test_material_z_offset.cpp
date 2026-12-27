// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_material_z_offset.cpp
 * @brief The per-material Z offset capability module (prestonbrown/helixscreen#2142).
 *
 * Generic code reaches a storage scheme only through a printer's object list,
 * so these tests do the same: each row is selected by the macros a printer
 * exposes, never by name.
 */

#include "material_z_offset.h"
#include "moonraker_types.h"
#include "printer_discovery.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;
namespace mz = helix::material_zoffset;

namespace {

/// A printer whose objects list carries the given objects and gcode macros.
PrinterDiscovery printer_with(const std::vector<const char*>& macros, bool save_variables) {
    json objects = json::array({"gcode_move", "toolhead", "bed_mesh"});
    if (save_variables) {
        objects.push_back("save_variables");
    }
    for (const char* m : macros) {
        objects.push_back(std::string("gcode_macro ") + m);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

PrinterDiscovery vars_printer() {
    return printer_with({"START_PRINT", "_START_PRINT_VARS"}, false);
}

PrinterDiscovery helix_printer(bool save_variables = true) {
    return printer_with({"_HELIX_STATE", "HELIX_MATERIAL_OFFSET", "_HELIX_MATERIAL"},
                        save_variables);
}

json vars_frame(const json& vars) {
    return json{{"gcode_macro _START_PRINT_VARS", vars}};
}

} // namespace

// Detection

TEST_CASE("material zoffset: each setup step stays until it is done or not needed",
          "[material_zoffset][pa_tuner][material_setup]") {
    // The helper call is what HelixScreen's row and a printer with no row need.
    CHECK(mz::helper_call_macro(helix_printer()) == "HELIX_MATERIAL_OFFSET");
    CHECK(mz::helper_call_macro(printer_with({"START_PRINT"}, true)) == "HELIX_MATERIAL_OFFSET");
    CHECK(mz::helper_call_macro(vars_printer()).empty());
    CHECK(mz::helper_call_macro(printer_with({"SAVE_ZMOD_DATA", "_TEST_POINT"}, true)).empty());

    struct Row {
        const char* name;
        bool installed;
        const char* helper;
        std::optional<bool> start_calls; // unread until PRINT_START was looked at
        bool slicer_done;
        bool install, print_start, slicer;
        bool start_managed = false, managed = false;
    };
    const char* h = "HELIX_MATERIAL_OFFSET";
    const Row rows[] = {
        {"nothing yet", false, h, std::nullopt, false, true, true, true},
        {"installed", true, h, false, false, false, true, true},
        {"PRINT_START unread", true, h, std::nullopt, false, false, true, true},
        {"PRINT_START calls it", true, h, true, false, false, false, true},
        {"slicer done", true, h, true, true, false, false, false},
        {"start macro keeps the table", true, "", std::nullopt, false, false, false, false},
        {"firmware keeps PRINT_START", true, h, false, false, false, false, false, true, true},
        {"its slicer line done", true, h, false, true, false, false, false, true, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto steps =
            mz::setup_steps(r.installed, r.helper, r.start_calls, r.slicer_done, r.start_managed);
        CHECK(steps.install == r.install);
        CHECK(steps.print_start == r.print_start);
        CHECK(steps.slicer == r.slicer);
        CHECK(steps.managed == r.managed);
    }
}

// Reading

TEST_CASE("material zoffset: reading HelixScreen's macro", "[material_zoffset]") {
    auto hw = helix_printer();
    mz::Table t;
    json frame = {
        {"save_variables",
         {{"variables",
           {{"helix_zoffset_petg", 0.08}, {"helix_zoffset_default", 0}, {"zoffset", 1.0}}}}},
        {"bed_mesh", {{"profiles", {{"helix_petg", json::object()}, {"default", json::object()}}}}},
        {"gcode_macro _HELIX_MATERIAL", {{"applied", "PETG"}, {"apply_count", 3}}}};
    REQUIRE(mz::merge_status(hw, frame, t));
    CHECK(t.offsets == std::map<std::string, int>{{"petg", 80}, {"default", 0}});
    CHECK(t.meshes == std::set<std::string>{"petg"});
    CHECK(t.applied == "PETG");
    CHECK(t.apply_count == 3);

    SECTION("a profiles object replaces the mesh set") {
        CHECK(mz::merge_status(hw, json{{"bed_mesh", {{"profiles", json::object()}}}}, t));
        CHECK(t.meshes.empty());
    }
    SECTION("the _START_PRINT_VARS schema is not read on this printer") {
        CHECK_FALSE(mz::merge_status(hw, vars_frame({{"offset_abs", 0.2}}), t));
    }
}

// Writing

TEST_CASE("material zoffset: what a save sends", "[material_zoffset]") {
    SECTION("_START_PRINT_VARS: live variable plus the file") {
        auto hw = vars_printer();
        mz::Table t;
        t.offsets = {{"petg", 0}, {"default", 0}};
        auto plan = mz::write_plan(hw, t, "PETG", 80);
        REQUIRE(plan.has_value());
        CHECK(plan->gcode == "SET_GCODE_VARIABLE MACRO=_START_PRINT_VARS VARIABLE=offset_petg "
                             "VALUE=0.080");
        CHECK(plan->edits_config_file);
        CHECK(plan->live_now);
        CHECK(mz::config_section(hw) == "gcode_macro _start_print_vars");

        auto def = mz::write_plan(hw, t, "", -25);
        REQUIRE(def.has_value());
        CHECK(def->gcode == "SET_GCODE_VARIABLE MACRO=_START_PRINT_VARS VARIABLE=offset_default "
                            "VALUE=-0.025");
    }
    SECTION("_START_PRINT_VARS: a material the macro does not define yet is file-only") {
        // SET_GCODE_VARIABLE rejects a variable the section does not declare.
        auto plan = mz::write_plan(vars_printer(), {}, "ASA", 120);
        REQUIRE(plan.has_value());
        CHECK(plan->gcode.empty());
        CHECK(plan->edits_config_file);
        CHECK_FALSE(plan->live_now);
    }
    SECTION("HelixScreen's macro: SAVE_VARIABLE, which persists at once") {
        auto hw = helix_printer();
        auto plan = mz::write_plan(hw, {}, "PETG-CF", 1234);
        REQUIRE(plan.has_value());
        CHECK(plan->gcode == "SAVE_VARIABLE VARIABLE=helix_zoffset_petg_cf VALUE=1.234");
        CHECK_FALSE(plan->edits_config_file);
        CHECK(plan->live_now);
        CHECK(mz::config_section(hw).empty());
        CHECK_FALSE(mz::write_plan(hw, {}, "PA/CF", 10).has_value());
    }
    SECTION("no plan ever folds the offset into the probe or restarts Klipper") {
        for (const auto& hw : {vars_printer(), helix_printer()}) {
            for (const char* m : {"PLA", "", "PETG"}) {
                auto plan = mz::write_plan(hw, {{{"pla", 1}}, {}, "", -1}, m, 50);
                REQUIRE(plan.has_value());
                CHECK(plan->gcode.find("Z_OFFSET_APPLY") == std::string::npos);
                CHECK(plan->gcode.find("SAVE_CONFIG") == std::string::npos);
            }
        }
    }
}

TEST_CASE("material zoffset: meshes and the screen's material hint", "[material_zoffset]") {
    auto helix = helix_printer();
    auto vars = vars_printer();
    CHECK(mz::stores_mesh(helix));
    CHECK(mz::mesh_profile_name(helix, "PETG") == "helix_petg");
    CHECK(mz::mesh_profile_name(helix, "PA/CF").empty());
    CHECK_FALSE(mz::stores_mesh(vars));
    CHECK(mz::mesh_profile_name(vars, "PETG").empty());

    // The hint names the file it is for; the macro ignores it for any other
    // job, so a start that never reached PRINT_START cannot leak it.
    const std::string clear =
        "SET_GCODE_VARIABLE MACRO=_HELIX_MATERIAL VARIABLE=next VALUE='\"\"'\n"
        "SET_GCODE_VARIABLE MACRO=_HELIX_MATERIAL VARIABLE=next_file "
        "VALUE='\"\"'";
    CHECK(mz::start_hint_gcode(helix, "PETG", "parts/benchy v2.gcode") ==
          "SET_GCODE_VARIABLE MACRO=_HELIX_MATERIAL VARIABLE=next VALUE='\"PETG\"'\n"
          "SET_GCODE_VARIABLE MACRO=_HELIX_MATERIAL VARIABLE=next_file "
          "VALUE='\"parts/benchy v2.gcode\"'");
    // No material, one the macro cannot key, or a file name the G-code line
    // cannot carry: the hint is cleared rather than left for another job.
    CHECK(mz::start_hint_gcode(helix, " ", "a.gcode") == clear);
    CHECK(mz::start_hint_gcode(helix, "PA/CF", "a.gcode") == clear);
    for (const char* name :
         {"it's.gcode", "a\"b.gcode", "a#b.gcode", "a;b.gcode", "a\\b.gcode", ""}) {
        CAPTURE(name);
        CHECK(mz::start_hint_gcode(helix, "PETG", name) == clear);
    }
    CHECK(mz::start_hint_gcode(vars, "PETG", "a.gcode").empty());
}

// The primary material

TEST_CASE("material zoffset: the primary material", "[material_zoffset]") {
    using TM = mz::ToolMaterial;
    CHECK(mz::primary_material({{0, 12.0, "PLA"}, {1, 40.5, "PETG"}, {2, 3.0, "TPU"}}) == "PETG");
    CHECK(mz::primary_material({{0, 10.0, "PLA"}, {1, 10.0, "PETG"}}) == "PLA");
    CHECK(mz::primary_material({{1, 10.0, "PETG"}, {0, 10.0, "PLA"}}) == "PLA");
    // The heaviest tool has no material: the heaviest one that names one.
    CHECK(mz::primary_material({{0, 50.0, ""}, {1, 10.0, "ABS"}}) == "ABS");
    // No grams at all: the first named.
    CHECK(mz::primary_material({TM{0, 0.0, ""}, TM{1, 0.0, "ASA"}, TM{2, 0.0, "PLA"}}) == "ASA");
    CHECK(mz::primary_material({{-1, 30.0, "PETG"}}) == "PETG");
    CHECK(mz::primary_material({}).empty());

    SECTION("from a sliced file") {
        FileMetadata md;
        md.filament_type = "PLA;PETG";
        CHECK(mz::primary_material_for_file(md, {}, 1.75f) == "PLA");
        CHECK(mz::primary_material_for_file(md, {2.0, 30.0}, 1.75f) == "PETG");
        md.filament_weights = {25.0, 4.0};
        // The metadata's own per-tool grams win over the footer's.
        CHECK(mz::primary_material_for_file(md, {2.0, 30.0}, 1.75f) == "PLA");
    }

    CHECK(mz::first_filament("PLA;PETG") == "PLA");
    CHECK(mz::first_filament(" PETG ") == "PETG");
    CHECK(mz::first_filament("").empty());
}
