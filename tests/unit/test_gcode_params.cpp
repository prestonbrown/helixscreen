// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/gcode_params.h"
#include "macro_executor.h"

#include "../catch_amalgamated.hpp"

using helix::gcode::gcode_param_value;
using helix::gcode::is_traditional_gcode;

TEST_CASE("gcode_param_value reads KEY=value as Klipper does", "[gcode_params]") {
    CHECK(gcode_param_value("SET_FAN_SPEED FAN=nevermore SPEED=0.5", "SPEED") == "0.5");
    CHECK(gcode_param_value("EXCLUDE_OBJECT_DEFINE NAME='part 1' CENTER=1,2", "NAME") == "part 1");
    CHECK(gcode_param_value("M117 MSG=\"hello there\"", "MSG") == "hello there");
    CHECK_FALSE(gcode_param_value("SET_FAN_SPEED FAN=a", "SPEED"));
    CHECK_FALSE(gcode_param_value("SET_FAN_SPEED SPEED=", "SPEED"));
    CHECK_FALSE(gcode_param_value("M117 MSG=''", "MSG"));
}

TEST_CASE("gcode_param_value matches a whole key, never the tail of a longer one",
          "[gcode_params]") {
    const char* line = "SET_PRESSURE_ADVANCE TIME_OFFSET=0.002 OFFSET=0.1";
    CHECK(gcode_param_value(line, "OFFSET") == "0.1");
    CHECK(gcode_param_value(line, "TIME_OFFSET") == "0.002");
    CHECK_FALSE(gcode_param_value("SET_PRESSURE_ADVANCE TIME_OFFSET=0.002", "OFFSET"));
}

TEST_CASE("is_traditional_gcode matches Klipper: a letter, then a number", "[gcode_params]") {
    CHECK(is_traditional_gcode("M604"));
    CHECK(is_traditional_gcode("G28"));
    CHECK(is_traditional_gcode("T0"));
    CHECK(is_traditional_gcode("m603"));
    CHECK(is_traditional_gcode("M604 S250"));
    CHECK_FALSE(is_traditional_gcode("LOAD_FILAMENT"));
    CHECK_FALSE(is_traditional_gcode("M"));
    CHECK_FALSE(is_traditional_gcode("M60A"));
    CHECK_FALSE(is_traditional_gcode("T0_LOAD"));
    CHECK_FALSE(is_traditional_gcode("_M604"));
    CHECK_FALSE(is_traditional_gcode(""));
}

TEST_CASE("A traditional macro gets letter-value params, an extended one KEY=VALUE",
          "[gcode_params][macro]") {
    helix::MacroParamResult r;
    r.params = {{"S", "250"}};
    // Klipper reads "M604 S=250" as S="=250", which the QIDI macro turns into 0 (#2318).
    CHECK(helix::build_macro_gcode("M604", r) == "M604 S250");
    CHECK(helix::build_macro_gcode("M603", r) == "M603 S250");
    r.params = {{"EXTRUDER_TEMP", "250"}};
    CHECK(helix::build_macro_gcode("LOAD_FILAMENT", r) == "LOAD_FILAMENT EXTRUDER_TEMP=250");
}

TEST_CASE("A traditional macro drops a param Klipper would split, and keeps the numbers",
          "[gcode_params][macro]") {
    helix::MacroParamResult r;
    // Klipper would read MATERIALPLA as one key, and "1 2" as two params.
    r.params = {{"MATERIAL", "PLA"}, {"MSG", "1 2"}, {"S", "250"}, {"X", "-1.5"}, {"E", ".4"}};
    CHECK(helix::build_macro_gcode("M600", r) == "M600 E.4 S250 X-1.5");
    // A number with a letter in it splits too: S5X100 is S=5 and X=100.
    r.params = {{"S", "5X100"}, {"T", "1E5"},   {"U", "220C"},
                {"V", "-"},     {"W", "1.2.3"}, {"Z", "+3"}};
    CHECK(helix::build_macro_gcode("M600", r) == "M600 Z+3");
    // An extended command still carries any value.
    r.params = {{"MATERIAL", "PLA"}};
    CHECK(helix::build_macro_gcode("LOAD_FILAMENT", r) == "LOAD_FILAMENT MATERIAL=PLA");
}
