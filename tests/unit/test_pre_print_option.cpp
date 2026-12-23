// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_pre_print_option.cpp
 * @brief Pre-print options: parsing, option-set order and G-code rendering
 */

#include "pre_print_option.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using nlohmann::json;

namespace {

/// "id|category|order|default|needs_material|strategy and its fields"
std::string option_summary(const PrePrintOption& o) {
    const char* category = o.category == PrePrintCategory::Mechanical   ? "mechanical"
                           : o.category == PrePrintCategory::Quality    ? "quality"
                           : o.category == PrePrintCategory::Monitoring ? "monitoring"
                                                                        : "other";
    std::string s = o.id + "|" + category + "|" + std::to_string(o.order) + "|" +
                    (o.default_enabled ? "on" : "off") + "|" + (o.needs_material ? "1" : "0") + "|";
    if (const auto* m = std::get_if<PrePrintStrategyMacroParam>(&o.strategy)) {
        s += "macro " + m->param_name + " " + m->enable_value + " " + m->skip_value + " " +
             m->default_value;
    } else if (const auto* g = std::get_if<PrePrintStrategyPreStartGcode>(&o.strategy)) {
        s += std::string(g->emit_when_disabled ? "gcode " : "gcode-on-only ") + g->gcode_template;
    } else if (const auto* q = std::get_if<PrePrintStrategyQueueAheadJob>(&o.strategy)) {
        s += "job " + q->job_path;
    } else if (const auto* r = std::get_if<PrePrintStrategyRuntimeCommand>(&o.strategy)) {
        s += "command " + r->command_enabled + " " + r->command_disabled;
    }
    return s;
}

} // namespace

TEST_CASE("parse_pre_print_option reads each strategy and its fields",
          "[pre_print_option][parse]") {
    struct Row {
        const char* option;
        PrePrintStrategyKind kind;
        const char* parsed;
    };
    const Row rows[] = {
        {R"({"id": "bed_mesh", "category": "mechanical", "order": 10, "default_enabled": true,
             "strategy": "macro_param", "param_name": "BED_MESH", "enable_value": "1",
             "skip_value": "0", "default_value": "1"})",
         PrePrintStrategyKind::MacroParam, "bed_mesh|mechanical|10|on|0|macro BED_MESH 1 0 1"},
        {R"({"id": "ai_detect", "category": "monitoring", "order": 10, "default_enabled": false,
             "strategy": "pre_start_gcode", "gcode_template": "LOAD_AI_RUN SWITCH={value}"})",
         PrePrintStrategyKind::PreStartGcode,
         "ai_detect|monitoring|10|off|0|gcode LOAD_AI_RUN SWITCH={value}"},
        // A macro with no on/off switch can only be "run it, or send nothing".
        {R"({"id": "flow", "category": "quality", "default_enabled": false, "needs_material": true,
             "strategy": "pre_start_gcode", "gcode_template": "M", "emit_when_disabled": false})",
         PrePrintStrategyKind::PreStartGcode, "flow|quality|0|off|1|gcode-on-only M"},
        {R"({"id": "pa_cal", "category": "quality", "default_enabled": false,
             "strategy": "queue_ahead_job", "job_path": "/calibration/pa_cal.gcode"})",
         PrePrintStrategyKind::QueueAheadJob,
         "pa_cal|quality|0|off|0|job /calibration/pa_cal.gcode"},
        {R"({"id": "waste_chute", "category": "monitoring", "default_enabled": false,
             "strategy": "runtime_command", "command_enabled": "WASTE_CHUTE_OPEN",
             "command_disabled": "WASTE_CHUTE_CLOSE"})",
         PrePrintStrategyKind::RuntimeCommand,
         "waste_chute|monitoring|0|off|0|command WASTE_CHUTE_OPEN WASTE_CHUTE_CLOSE"},
    };
    for (const Row& row : rows) {
        INFO(row.parsed);
        const auto parsed = parse_pre_print_option(json::parse(row.option));
        REQUIRE(parsed.has_value());
        CHECK(parsed->strategy_kind == row.kind);
        CHECK(option_summary(*parsed) == row.parsed);
    }
    const auto keyed = parse_pre_print_option({{"id", "x"},
                                               {"label_key", "a.label"},
                                               {"description_key", "a.description"},
                                               {"strategy", "pre_start_gcode"},
                                               {"gcode_template", "M"}});
    REQUIRE(keyed.has_value());
    CHECK(keyed->label_key == "a.label");
    CHECK(keyed->description_key == "a.description");
}

TEST_CASE("parse_pre_print_option rejects an unknown strategy or a missing field",
          "[pre_print_option][parse]") {
    for (const char* bad : {
             R"({"id": "weird", "strategy": "telepathy", "param_name": "X"})",
             R"({"strategy": "macro_param", "param_name": "X"})",
             R"({"id": "x", "param_name": "X"})",
             R"({"id": "x", "strategy": "macro_param"})",
             // No value would render as "PARAM=", which the macro misparses.
             R"({"id": "x", "strategy": "macro_param", "param_name": "P", "skip_value": "0"})",
             R"({"id": "x", "strategy": "macro_param", "param_name": "P", "enable_value": "1"})",
             R"({"id": "x", "strategy": "macro_param", "param_name": "P", "enable_value": "",
                 "skip_value": "0"})",
             R"({"id": "x", "strategy": "pre_start_gcode"})",
         }) {
        CAPTURE(bad);
        CHECK_FALSE(parse_pre_print_option(json::parse(bad)).has_value());
    }
}

// parse_pre_print_option_set — set-level behavior

TEST_CASE("parse_pre_print_option_set sorts by (category, order)", "[pre_print_option][set]") {
    // Intentionally out-of-order input: monitoring first, then mixed orders.
    json j = {{"macro_name", "START_PRINT"},
              {"options", json::array({
                              {{"id", "ai_detect"},
                               {"category", "monitoring"},
                               {"order", 10},
                               {"strategy", "pre_start_gcode"},
                               {"gcode_template", "LOAD_AI_RUN SWITCH={value}"}},
                              {{"id", "qgl"},
                               {"category", "mechanical"},
                               {"order", 20},
                               {"strategy", "macro_param"},
                               {"param_name", "QGL"},
                               {"enable_value", "1"},
                               {"skip_value", "0"}},
                              {{"id", "nozzle_clean"},
                               {"category", "quality"},
                               {"order", 10},
                               {"strategy", "macro_param"},
                               {"param_name", "NOZZLE_CLEAN"},
                               {"enable_value", "1"},
                               {"skip_value", "0"}},
                              {{"id", "bed_mesh"},
                               {"category", "mechanical"},
                               {"order", 10},
                               {"strategy", "macro_param"},
                               {"param_name", "BED_MESH"},
                               {"enable_value", "1"},
                               {"skip_value", "0"}},
                          })}};

    auto set = parse_pre_print_option_set(j);
    REQUIRE(set.options.size() == 4);

    // Expected order: mechanical/10 (bed_mesh), mechanical/20 (qgl),
    //                 quality/10 (nozzle_clean), monitoring/10 (ai_detect)
    CHECK(set.options[0].id == "bed_mesh");
    CHECK(set.options[1].id == "qgl");
    CHECK(set.options[2].id == "nozzle_clean");
    CHECK(set.options[3].id == "ai_detect");

    // A macro name alone makes a set non-empty; only an input with nothing is empty().
    const auto no_options =
        parse_pre_print_option_set({{"macro_name", "START_PRINT"}, {"options", json::array()}});
    CHECK(no_options.options.empty());
    CHECK_FALSE(no_options.empty());
    CHECK(parse_pre_print_option_set(json::object()).empty());
}

TEST_CASE("sort_pre_print_options keeps tied options in input order past sixteen",
          "[pre_print_option][set]") {
    // Forty options over two categories, every order left at 0: past sixteen
    // items an unstable sort is free to shuffle the ties, and the rows show in
    // this order on screen.
    std::vector<PrePrintOption> options;
    std::vector<std::string> expected_quality;
    std::vector<std::string> expected_mechanical;
    for (int i = 0; i < 40; ++i) {
        PrePrintOption opt;
        opt.id = "opt_" + std::to_string(i);
        opt.category = (i % 3 == 0) ? PrePrintCategory::Mechanical : PrePrintCategory::Quality;
        options.push_back(opt);
        (opt.category == PrePrintCategory::Mechanical ? expected_mechanical : expected_quality)
            .push_back(opt.id);
    }
    std::vector<std::string> expected = expected_mechanical;
    expected.insert(expected.end(), expected_quality.begin(), expected_quality.end());

    helix::sort_pre_print_options(options);

    std::vector<std::string> ids;
    for (const auto& opt : options) {
        ids.push_back(opt.id);
    }
    REQUIRE(ids == expected);
}

// Rendering helpers

TEST_CASE("render_macro_param emits KEY=value for both states", "[pre_print_option][render]") {
    const auto opt = parse_pre_print_option({{"id", "bed_mesh"},
                                             {"strategy", "macro_param"},
                                             {"param_name", "BED_MESH"},
                                             {"enable_value", "1"},
                                             {"skip_value", "0"}});
    REQUIRE(opt.has_value());
    CHECK(render_macro_param(*opt, true) == "BED_MESH=1");
    CHECK(render_macro_param(*opt, false) == "BED_MESH=0");
}

TEST_CASE("render_pre_start_gcode fills the template from the job", "[pre_print_option][render]") {
    const char* kValue = "LOAD_AI_RUN SWITCH={value}";
    const char* kFile = "MESH GCODE_FILE='{file}'";
    const char* kTemps = "M BED_TEMP={bed_temp} EXTRUDER_TEMP={extruder_temp}";
    // K1's CX_ROUGH_G28 rejects EXTRUDER_TEMP=0 as out of range, so {?ext} drops the
    // parameter when the temperature is unknown. A bed target of 0 is a real cold bed.
    const char* kExt = "CX_ROUGH_G28{?ext} EXTRUDER_TEMP={extruder_temp}{/?} BED_TEMP={bed_temp}\n"
                       "CX_NOZZLE_CLEAR";
    struct Row {
        const char* tmpl;
        bool enabled;
        const char* file;
        int bed;
        int extruder;
        const char* gcode;
    };
    const Row rows[] = {
        {kValue, true, "", 0, 0, "LOAD_AI_RUN SWITCH=1"},
        {kValue, false, "", 0, 0, "LOAD_AI_RUN SWITCH=0"},
        // Without the file name a K2 Plus probes the whole bed.
        {kFile, true, "part.gcode", 0, 0, "MESH GCODE_FILE='part.gcode'"},
        {kFile, true, "", 0, 0, "MESH GCODE_FILE=''"},
        // Without BED_TEMP the macro cools to its own default, meshes, then reheats.
        {kTemps, true, "", 105, 260, "M BED_TEMP=105 EXTRUDER_TEMP=260"},
        {kTemps, true, "", 0, 0, "M BED_TEMP=0 EXTRUDER_TEMP=0"},
        {kExt, true, "", 55, 220, "CX_ROUGH_G28 EXTRUDER_TEMP=220 BED_TEMP=55\nCX_NOZZLE_CLEAR"},
        {kExt, true, "", 0, 0, "CX_ROUGH_G28 BED_TEMP=0\nCX_NOZZLE_CLEAR"},
        {kExt, true, "", 55, 0, "CX_ROUGH_G28 BED_TEMP=55\nCX_NOZZLE_CLEAR"},
        {kExt, true, "", 0, 220, "CX_ROUGH_G28 EXTRUDER_TEMP=220 BED_TEMP=0\nCX_NOZZLE_CLEAR"},
    };
    for (const Row& row : rows) {
        INFO(row.gcode);
        const auto opt = parse_pre_print_option(
            {{"id", "bed_mesh"}, {"strategy", "pre_start_gcode"}, {"gcode_template", row.tmpl}});
        REQUIRE(opt.has_value());
        PreStartGcodeContext ctx;
        ctx.filename = row.file;
        ctx.bed_temp = row.bed;
        ctx.extruder_temp = row.extruder;
        CHECK(render_pre_start_gcode(*opt, row.enabled, ctx) == row.gcode);
    }
}
