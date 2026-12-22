// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_param_cache.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::CachedMacroInfo;
using helix::find_printer_stop_call;
using helix::MacroParamCache;
using helix::MacroParamKnowledge;

TEST_CASE("MacroParamCache reads each macro's parameters from its template",
          "[macro_param_cache]") {
    auto& cache = MacroParamCache::instance();
    cache.clear();

    // One macro of each shape. Klipper returns section names in either case, and variable_*
    // fields are a macro's own state, never a parameter.
    nlohmann::json config;
    config["gcode_macro clean_nozzle"] = {
        {"gcode", "{% set TEMP = params.TEMP|default(240)|int %}\nG1 E10"}};
    config["gcode_macro cancel_print"] = {{"gcode", "TURN_OFF_HEATERS\nBASE_CANCEL"}};
    config["gcode_macro WIPE"] = {{"gcode", "G1 X{start_x}"}, {"variable_start_x", "265"}};
    config["gcode_macro start_print"] = {
        {"gcode", "{% set BED_TEMP = params.BED_TEMP|default(60)|float %}\n"
                  "{% set EXTRUDER_TEMP = params.EXTRUDER_TEMP|default(200)|float %}\nG28"},
        {"variable_idle_state", "false"}};
    config["gcode_macro bedfanvars"] = {{"gcode", ""}, {"variable_fast", "0.6"}};
    config["gcode_macro no_gcode"] = {{"description", "test"}};
    cache.populate_from_configfile(config, {"CLEAN_NOZZLE", "WIPE", "GET_VARIABLE"});

    using K = MacroParamKnowledge;
    struct Row {
        const char* name;
        K knowledge;
        std::vector<std::pair<std::string, std::string>> params; // name, default
    };
    const Row rows[] = {
        {"CLEAN_NOZZLE", K::KNOWN_PARAMS, {{"TEMP", "240"}}},
        {"Clean_Nozzle", K::KNOWN_PARAMS, {{"TEMP", "240"}}},
        {"CANCEL_PRINT", K::KNOWN_NO_PARAMS, {}},
        {"wipe", K::KNOWN_NO_PARAMS, {}},
        {"START_PRINT", K::KNOWN_PARAMS, {{"BED_TEMP", "60"}, {"EXTRUDER_TEMP", "200"}}},
        {"BEDFANVARS", K::KNOWN_NO_PARAMS, {}},
        {"NO_GCODE", K::KNOWN_NO_PARAMS, {}},
        {"GET_VARIABLE", K::UNKNOWN, {}}, // listed, not in the configfile
        {"NONEXISTENT_MACRO", K::UNKNOWN, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto info = cache.get(row.name);
        CHECK(info.knowledge == row.knowledge);
        REQUIRE(info.params.size() == row.params.size());
        for (size_t i = 0; i < row.params.size(); ++i) {
            CHECK(info.params[i].name == row.params[i].first);
            CHECK(info.params[i].default_value == row.params[i].second);
            CHECK_FALSE(info.params[i].is_variable);
        }
    }

    cache.clear();
    CHECK(cache.get("CLEAN_NOZZLE").knowledge == K::UNKNOWN);
}

TEST_CASE("find_printer_stop_call reads an action_emergency_stop call",
          "[macro_param_cache][printer_stop]") {
    struct Row {
        const char* tmpl;
        bool calls;
        const char* message;
    };
    const Row rows[] = {
        {"{action_emergency_stop(\"M729 is not supported\")}", true, "M729 is not supported"},
        {"G28\n{ action_emergency_stop( 'Stop here' ) }", true, "Stop here"},
        // An argument Klipper has to evaluate, or none, is a call with no message.
        {"{action_emergency_stop(params.WHY)}", true, ""},
        {"{action_emergency_stop(\"Bad: \" ~ params.X)}", true, ""},
        {R"({action_emergency_stop("say \"no\"")})", true, ""},
        {"{action_emergency_stop()}", true, ""},
        {"M117 hello\nG28", false, ""},
        {"{action_respond_info(\"x\")}", false, ""},
        {"{my_action_emergency_stop(\"x\")}", false, ""},
        {"{# action_emergency_stop is not used #}", false, ""},
        {"", false, ""},
    };
    for (const auto& row : rows) {
        INFO(row.tmpl);
        const auto call = find_printer_stop_call(row.tmpl);
        CHECK(call.calls == row.calls);
        CHECK(call.message == row.message);
    }
}

TEST_CASE("MacroParamCache records which macros stop the printer",
          "[macro_param_cache][printer_stop]") {
    auto& cache = MacroParamCache::instance();
    cache.clear();
    REQUIRE_FALSE(cache.is_populated());

    nlohmann::json config;
    config["gcode_macro M729"] = {{"gcode", "{action_emergency_stop(\"M729 is not supported\")}"}};
    config["gcode_macro m8213"] = {{"gcode", "{action_emergency_stop(params.WHY)}"}};
    config["gcode_macro clean_nozzle"] = {{"gcode", "G1 E10"}};
    cache.populate_from_configfile(config, {});

    CHECK(cache.is_populated());
    CHECK(cache.get("M729").stops_printer);
    CHECK(cache.get("M729").stop_message == "M729 is not supported");
    CHECK(cache.get("M8213").stops_printer);
    CHECK(cache.get("M8213").stop_message.empty());
    CHECK_FALSE(cache.get("CLEAN_NOZZLE").stops_printer);
    CHECK(cache.printer_stop_commands() ==
          std::map<std::string, std::string>{{"M729", "M729 is not supported"}, {"M8213", ""}});

    cache.clear();
    CHECK_FALSE(cache.is_populated());
    CHECK(cache.printer_stop_commands().empty());
}

TEST_CASE("MacroParamCache generation moves whenever the macro set may have changed",
          "[macro_param_cache][printer_stop]") {
    auto& cache = MacroParamCache::instance();
    cache.clear();
    const uint64_t cleared = cache.generation();

    nlohmann::json config;
    config["gcode_macro M729"] = {{"gcode", "{action_emergency_stop(\"no\")}"}};
    cache.populate_from_configfile(config, {});
    const uint64_t populated = cache.generation();
    CHECK(populated != cleared);
    CHECK(cache.is_populated());

    SECTION("a clear moves it again") {
        cache.clear();
        CHECK(cache.generation() != populated);
    }

    SECTION("a second populate moves it, so an answer from the first is not current") {
        cache.populate_from_configfile(config, {});
        CHECK(cache.generation() != populated);
    }

    SECTION("a configfile that is not an object populates nothing and still moves it") {
        cache.populate_from_configfile(nlohmann::json("not an object"), {});
        CHECK_FALSE(cache.is_populated());
        CHECK(cache.printer_stop_commands().empty());
        CHECK(cache.generation() != populated);
    }

    cache.clear();
}

using helix::template_temperature_use;

TEST_CASE("template_temperature_use reads targets, and commands behind Jinja blocks",
          "[macro_param_cache][m141]") {
    const auto use =
        template_temperature_use("{% set s = params.S|default(0)|int %}\n"
                                 "{# a comment #}\n"
                                 "SET_HEATER_TEMPERATURE HEATER=Chamber TARGET={params.S}\n"
                                 "  set_temperature_fan_target temperature_fan=exhaust target=30\n"
                                 "SET_HEATER_TEMPERATURE HEATER={printer.foo.heater} TARGET=0\n"
                                 "{% if s > 40 %} _CHAMBER_HEAT S={s} {% endif %}\n"
                                 "RESPOND MSG=\"ok\"\n");
    CHECK(use.targets ==
          std::vector<std::string>{"heater chamber", "temperature_fan exhaust", "heater *"});
    CHECK(use.commands ==
          std::vector<std::string>{"SET_HEATER_TEMPERATURE", "SET_TEMPERATURE_FAN_TARGET",
                                   "SET_HEATER_TEMPERATURE", "_CHAMBER_HEAT", "RESPOND"});
}

namespace {

/// A configfile with an M141 and the macros it may call. Bodies are what each
/// test case sets; a null body leaves the macro listed but unreadable.
void populate_m141(const nlohmann::json& macros) {
    nlohmann::json config = nlohmann::json::object();
    std::unordered_set<std::string> known;
    for (const auto& [name, body] : macros.items()) {
        known.insert(name);
        if (!body.is_null()) {
            config["gcode_macro " + name] = {{"gcode", body}};
        }
    }
    MacroParamCache::instance().populate_from_configfile(config, known);
}

} // namespace

TEST_CASE("macro_sets_target answers for the chamber heater", "[macro_param_cache][m141]") {
    auto& cache = MacroParamCache::instance();
    const std::string heater = "heater_generic chamber";

    SECTION("a fan-only M141 never reaches the heater") {
        populate_m141({{"M141", "SET_TEMPERATURE_FAN_TARGET temperature_fan=chamber "
                                "target={params.S|default(0)}"}});
        CHECK(cache.macro_sets_target("m141", heater) == std::optional<bool>(false));
        // The fan it names is a target too, just not this one.
        CHECK(cache.macro_sets_target("M141", "temperature_fan chamber") ==
              std::optional<bool>(true));
    }
    SECTION("an M141 that sets the heater reaches it") {
        populate_m141({{"M141", "SET_HEATER_TEMPERATURE HEATER=chamber TARGET={params.S}"}});
        CHECK(cache.macro_sets_target("M141", heater) == std::optional<bool>(true));
    }
    SECTION("a heater named by a template may be this one") {
        populate_m141({{"M141", "SET_HEATER_TEMPERATURE HEATER={h} TARGET={params.S}"}});
        CHECK(cache.macro_sets_target("M141", heater) == std::optional<bool>(true));
    }
    SECTION("a call into another macro is followed") {
        populate_m141(
            {{"M141", "{% if params.S|int > 0 %} _CHAMBER_SET S={params.S} {% endif %}"},
             {"_CHAMBER_SET", "SET_HEATER_TEMPERATURE HEATER=chamber TARGET={params.S}"}});
        CHECK(cache.macro_sets_target("M141", heater) == std::optional<bool>(true));
    }
    SECTION("a call into a macro with no readable body is unknown") {
        populate_m141({{"M141", "_CHAMBER_SET S={params.S}"}, {"_CHAMBER_SET", nullptr}});
        CHECK_FALSE(cache.macro_sets_target("M141", heater).has_value());
    }
    SECTION("macros that call each other do not loop") {
        populate_m141({{"M141", "_A"}, {"_A", "_B"}, {"_B", "_A"}});
        CHECK(cache.macro_sets_target("M141", heater) == std::optional<bool>(false));
    }
    SECTION("an M141 with no readable body is unknown") {
        populate_m141({{"M141", nullptr}});
        CHECK_FALSE(cache.macro_sets_target("M141", heater).has_value());
    }
    SECTION("a bare heater name matches a bare HEATER=") {
        populate_m141({{"M141", "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=0"}});
        CHECK(cache.macro_sets_target("M141", "extruder") == std::optional<bool>(true));
        CHECK(cache.macro_sets_target("M141", heater) == std::optional<bool>(false));
    }
    cache.clear();
}
