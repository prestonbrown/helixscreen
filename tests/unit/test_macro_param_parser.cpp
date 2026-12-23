// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/load_filament_expression_default.h"
#include "../ui_test_utils.h"
#include "favorite_macro_widget.h"
#include "lvgl.h"

#include "../catch_amalgamated.hpp"

using helix::macro_param_placeholder;
using helix::MacroDefaultKind;
using helix::MacroParam;
using helix::parse_macro_params;

TEST_CASE("parse_macro_params finds each parameter once, with its default", "[macro_params]") {
    struct Row {
        const char* name;
        const char* tmpl;
        std::vector<std::pair<std::string, std::string>> params; // name, default
    };
    const Row rows[] = {
        {"empty", "", {}},
        {"no params", "G28\nG1 X0 Y0 Z5", {}},
        {"dot access",
         "{% set extruder_temp = params.EXTRUDER_TEMP %}\n{% set bed_temp = params.BED_TEMP %}",
         {{"EXTRUDER_TEMP", ""}, {"BED_TEMP", ""}}},
        {"single-quoted bracket", "{% set temp = params['EXTRUDER'] %}", {{"EXTRUDER", ""}}},
        {"double-quoted bracket", R"({% set temp = params["BED_TEMP"] %})", {{"BED_TEMP", ""}}},
        {"space before the pipe",
         "{% set speed = params.SPEED | default(100) %}",
         {{"SPEED", "100"}}},
        {"dot and bracket",
         "{% set temp = params.EXTRUDER_TEMP|default(200) %}\n"
         "{% set bed = params['BED_TEMP']|default(60) %}\n"
         R"({% set material = params["MATERIAL"] %})",
         {{"EXTRUDER_TEMP", "200"}, {"BED_TEMP", "60"}, {"MATERIAL", ""}}},
        {"repeated reference",
         "{% set temp = params.TEMP %}\n{% if params.TEMP > 200 %}\nM104 S{params.TEMP}",
         {{"TEMP", ""}}},
        {"one name in both syntaxes",
         "{% set t = params.TEMP %}\n{% set t2 = params['TEMP'] %}",
         {{"TEMP", ""}}},
        {"lower case", "{% set t = params.temp %}", {{"TEMP", ""}}},
        {"a real PRINT_START",
         R"(
{% set extruder_temp = params.EXTRUDER_TEMP|default(200)|float %}
{% set bed_temp = params.BED_TEMP|default(60)|float %}
{% set chamber_temp = params.CHAMBER_TEMP|default(0)|float %}
{% set filament_type = params.FILAMENT_TYPE|default('PLA') %}
M140 S{bed_temp}
M104 S{extruder_temp}
{% if chamber_temp > 0 %}
  M141 S{chamber_temp}
{% endif %}
)",
         {{"EXTRUDER_TEMP", "200"},
          {"BED_TEMP", "60"},
          {"CHAMBER_TEMP", "0"},
          {"FILAMENT_TYPE", "PLA"}}},
        {"single-quoted in params",
         "{% if 'PURGE_LINE' in params %}\n  PURGE\n{% endif %}",
         {{"PURGE_LINE", ""}}},
        {"double-quoted in params", R"({% if "BED_TEMP" in params %})", {{"BED_TEMP", ""}}},
        {"not in params",
         "{% if 'SKIP_HEAT' not in params %}\n  M104 S200\n{% endif %}",
         {{"SKIP_HEAT", ""}}},
        {"in params keeps the dot-access default",
         "{% set bed = params.BED_TEMP|default(60) %}\n{% if 'BED_TEMP' in params %}{% endif %}",
         {{"BED_TEMP", "60"}}},
        {"in params beside dot access",
         "{% set bed_temp = params.BED_TEMP|default(60)|float %}\n"
         "{% if 'PURGE_LINE' in params %} PURGE {% endif %}\n"
         "{% if \"CHAMBER_TEMP\" in params %} M141 S{params.CHAMBER_TEMP} {% endif %}",
         {{"BED_TEMP", "60"}, {"CHAMBER_TEMP", ""}, {"PURGE_LINE", ""}}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto result = parse_macro_params(row.tmpl);
        REQUIRE(result.size() == row.params.size());
        for (size_t i = 0; i < row.params.size(); ++i) {
            CHECK(result[i].name == row.params[i].first);
            CHECK(result[i].default_value == row.params[i].second);
        }
    }
}

TEST_CASE("parse_raw_macro_params reads KEY=VALUE and reports the rest", "[macro_params]") {
    using Values = std::map<std::string, std::string>;
    struct Row {
        const char* text;
        Values values;
        std::vector<std::string> rejected;
    };
    const Row rows[] = {
        {"", {}, {}},
        {"   ", {}, {}},
        {"  TEMP=200   SPEED=50  ", {{"SPEED", "50"}, {"TEMP", "200"}}, {}},
        {"temp=200 name=MyVariable", {{"NAME", "MyVariable"}, {"TEMP", "200"}}, {}},
        {"JUSTVALUE temp=200 =5", {{"TEMP", "200"}}, {"JUSTVALUE", "=5"}},
        {"=value TEMP=200", {{"TEMP", "200"}}, {"=value"}},
    };
    for (const auto& row : rows) {
        INFO("\"" << row.text << "\"");
        std::vector<std::string> rejected;
        CHECK(helix::parse_raw_macro_params(row.text, &rejected) == row.values);
        CHECK(rejected == row.rejected);
    }

    // Formatting writes what parsing reads back.
    const Values values{{"PURGE", "1"}, {"LANE", "lane2"}};
    CHECK(helix::format_raw_macro_params(values) == "LANE=lane2 PURGE=1");
    CHECK(helix::parse_raw_macro_params(helix::format_raw_macro_params(values)) == values);
    CHECK(helix::format_raw_macro_params({}).empty());
}

TEST_CASE("parse_macro_params reads a default, what kind it is, and the hint it gives",
          "[macro_params][macro_defaults]") {
    lv_init_safe();
    using K = MacroDefaultKind;
    const char* const printer_default = lv_tr("Printer default");
    struct Row {
        const char* tmpl;
        const char* name;
        std::string value;
        K kind;
        std::string hint; // what the empty field shows
    };
    const Row rows[] = {
        {"{% set t = params.TEMP %}", "TEMP", "", K::Absent, "TEMP"},
        {"{% set t = params.TEMP|default(220)|int %}", "TEMP", "220", K::Literal, "220"},
        {"{% set z = params.Z_ADJUST|default(-0.5)|float %}", "Z_ADJUST", "-0.5", K::Literal,
         "-0.5"},
        {R"({% set m = params.MATERIAL|default('PLA') %})", "MATERIAL", "PLA", K::Literal, "PLA"},
        {R"({% set m = params.MATERIAL|default("PETG") %})", "MATERIAL", "PETG", K::Literal,
         "PETG"},
        {"{% set w = params.WIPE|default(false) %}", "WIPE", "false", K::Literal, "false"},
        // Jinja's capitalised constants.
        {"{% set x = params.X|default(None) %}", "X", "None", K::Literal, "None"},
        {"{% set y = params.Y|default(True) %}", "Y", "True", K::Literal, "True"},
        {"{% set t = params.TEMP | default (5) | int %}", "TEMP", "5", K::Literal, "5"},
        // Parentheses, and escaped quotes, inside the argument.
        {"{% set s = params.SPEED|default((printer.toolhead.max_velocity * 60))|int %}", "SPEED",
         "(printer.toolhead.max_velocity * 60)", K::Expression, printer_default},
        {R"({% set m = params.MSG|default('done (ok)') %})", "MSG", "done (ok)", K::Literal,
         "done (ok)"},
        {R"GC({% set m = params.MSG|default('it\'s done (ok)') %})GC", "MSG",
         R"GC(it\'s done (ok))GC", K::Literal, R"GC(it\'s done (ok))GC"},
        {R"GC({% set m = params.MSG|default("say \"hi\"") %})GC", "MSG", R"GC(say \"hi\")GC",
         K::Literal, R"GC(say \"hi\")GC"},
        // Quotes at both ends do not make one string literal.
        {R"({% set n = params.NAME|default('a' ~ suffix ~ 'b') %})", "NAME", "'a' ~ suffix ~ 'b'",
         K::Expression, printer_default},
        // A template that stops short has no default.
        {"M117 {params.MSG", "MSG", "", K::Absent, "MSG"},
        {"M117 {params['MSG']", "MSG", "", K::Absent, "MSG"},
        {"{% set t = params.TEMP|default(220 %}\nM109 S{t}", "TEMP", "", K::Absent, "TEMP"},
    };
    for (const auto& row : rows) {
        INFO(row.tmpl);
        const auto result = parse_macro_params(row.tmpl);
        REQUIRE(result.size() == 1);
        CHECK(result[0].name == row.name);
        CHECK(result[0].default_value == row.value);
        CHECK(result[0].default_kind == row.kind);
        CHECK(macro_param_placeholder(result[0]) == row.hint);
    }

    // A default read from printer state.
    const auto loading = parse_macro_params(helix::test::kLoadFilamentExpressionDefault);
    REQUIRE(loading.size() == 1);
    CHECK(loading[0].name == "EXTRUDER_TEMP");
    CHECK(loading[0].default_kind == K::Expression);
    CHECK(macro_param_placeholder(loading[0]) == printer_default);
}

TEST_CASE("parse_macro_params - a default that reads another parameter yields both",
          "[macro_params][macro_defaults]") {
    auto result = parse_macro_params("{% set a = params.A|default(params.B|default(1)) %}");

    REQUIRE(result.size() == 2);
    // A's default is computed on the printer from B, so it is not a value to show.
    CHECK(result[0].name == "A");
    CHECK(result[0].default_kind == MacroDefaultKind::Expression);
    CHECK(result[0].default_value == "params.B|default(1)");
    CHECK(result[1].name == "B");
    CHECK(result[1].default_kind == MacroDefaultKind::Literal);
    CHECK(result[1].default_value == "1");
}
