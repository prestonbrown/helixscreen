// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "afc_config_manager.h"
#include "klipper_config_parser.h"

#include <string>

#include "../catch_amalgamated.hpp"

// Realistic AFC.cfg content for test fixtures
static const std::string kAfcCfgContent = R"(# AFC Configuration
[AFC]
tool_start: extruder
tool_end: extruder
default_material_temps: PLA:210, ABS:250, PETG:235

[AFC_hub Turtle_1]
afc_bowden_length: 450
cut: True
cut_dist: 40
assisted_retract: False

[AFC_stepper lane1]
extruder: extruder
hub: Turtle_1

[AFC_stepper lane2]
extruder: extruder
hub: Turtle_1
)";

static const std::string kAfcMacroVarsContent = R"([gcode_macro AFC_MacroVars]
variable_ramming_volume: 0
variable_unloading_speed_start: 80
variable_cooling_tube_length: 15
variable_cooling_tube_retraction: 35
variable_purge_enabled: True
variable_purge_length: 30
variable_brush_enabled: False
)";

// Dirty tracking

TEST_CASE("AfcConfigManager write_key that fails puts the file's values back", "[afc_config]") {
    AfcConfigManager mgr(nullptr); // no API: every write fails
    mgr.load_from_string(kAfcCfgContent, "AFC/AFC.cfg");

    bool answered = false;
    bool ok = true;
    mgr.write_key("AFC_hub Turtle_1", "cut_dist", "55", [&](bool success, const std::string&) {
        answered = true;
        ok = success;
    });

    CHECK(answered);
    CHECK_FALSE(ok);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 40);
    CHECK_FALSE(mgr.has_unsaved_changes());
}

// Discard changes

TEST_CASE("AfcConfigManager discard reverts to original content", "[afc_config]") {
    AfcConfigManager mgr(nullptr);

    // Load content
    mgr.load_from_string(kAfcCfgContent, "AFC/AFC.cfg");

    // Verify original values
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "afc_bowden_length") == 450);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 40);

    // Modify values
    mgr.parser().set("AFC_hub Turtle_1", "afc_bowden_length", "600");
    mgr.parser().set("AFC_hub Turtle_1", "cut_dist", "50");

    // Verify modifications took effect
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "afc_bowden_length") == 600);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 50);

    // Discard changes
    mgr.discard_changes();

    // Verify original values are restored
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "afc_bowden_length") == 450);
    CHECK(mgr.parser().get_int("AFC_hub Turtle_1", "cut_dist") == 40);
    CHECK_FALSE(mgr.has_unsaved_changes());
}

// Integration with KlipperConfigParser

TEST_CASE("AfcConfigManager load_from_string resets previous state", "[afc_config]") {
    AfcConfigManager mgr(nullptr);

    // First load
    mgr.load_from_string(kAfcCfgContent, "AFC/AFC.cfg");
    mgr.parser().set("AFC", "tool_start", "extruder1");

    // Second load should reset everything
    mgr.load_from_string(kAfcMacroVarsContent, "AFC/AFC_Macro_Vars.cfg");
    CHECK_FALSE(mgr.has_unsaved_changes());
    CHECK(mgr.loaded_filename() == "AFC/AFC_Macro_Vars.cfg");
    CHECK_FALSE(mgr.parser().has_section("AFC"));
    CHECK(mgr.parser().has_section("gcode_macro AFC_MacroVars"));
}
