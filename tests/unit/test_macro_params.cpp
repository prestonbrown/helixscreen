// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav.h"

#include "../helix_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/load_filament_expression_default.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "display_settings_manager.h"
#include "favorite_macro_widget.h"
#include "lvgl.h"
#include "macro_fan_analyzer.h"
#include "macro_param_cache.h"
#include "macro_param_defaults.h"
#include "macro_param_overlay.h"

#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// The parameter panel's save mode edits a macro's saved defaults and runs nothing.

using ParamValues = std::map<std::string, std::string>;

namespace {

const char* const kParamsTemplate = "M117 T{params.TEMP|default(200)} S{params.SPEED|default(60)}";

} // namespace

class SaveModeFixture : public LVGLUITestFixture {
  public:
    SaveModeFixture() {
        // Synchronous close, so a dismissed panel is gone by the next drain.
        prev_animations_ = helix::DisplaySettingsManager::instance().get_animations_enabled();
        helix::DisplaySettingsManager::instance().set_animations_enabled(false);
    }

    ~SaveModeFixture() override {
        modal.close();
        process_lvgl(20);
        helix::DisplaySettingsManager::instance().set_animations_enabled(prev_animations_);
    }

    void press(const char* button) {
        lv_obj_t* found = lv_obj_find_by_name(modal.get_root(), button);
        REQUIRE(found != nullptr);
        lv_obj_send_event(found, LV_EVENT_CLICKED, nullptr);
    }

    /// The panel's push settles, so it reads as open and answers taps.
    void settle_open() {
        REQUIRE(modal.get_root() != nullptr);
        UITest::advance_ms(50);
    }

    void show_defaults(const ParamValues& values, bool ask = true) {
        helix::MacroParamDefaultRecord record;
        record.values = values;
        record.ask_for_params = ask;
        modal.show_for_defaults(lv_screen_active(), "MY_MACRO", params(), record,
                                [this](const helix::MacroParamDefaultRecord& saved) {
                                    ++saves;
                                    saved_record = saved;
                                });
        settle_open();
    }

    /// Save mode for an UNKNOWN macro: no declared parameters.
    void show_unknown_defaults(const ParamValues& values, bool ask = true) {
        helix::MacroParamDefaultRecord record;
        record.values = values;
        record.ask_for_params = ask;
        modal.show_for_defaults(lv_screen_active(), "PY_LOAD", {}, record,
                                [this](const helix::MacroParamDefaultRecord& saved) {
                                    ++saves;
                                    saved_record = saved;
                                });
        settle_open();
    }

    void show_unknown_run(const ParamValues& prefill) {
        modal.show_for_unknown_params(
            lv_screen_active(), "PY_LOAD",
            [this](const helix::MacroParamResult& result) {
                ++runs;
                run_result = result;
            },
            prefill);
        settle_open();
    }

    void show_run() {
        modal.show_for_macro(lv_screen_active(), "MY_MACRO", params(),
                             [this](const auto&) { ++runs; });
        settle_open();
    }

    static std::vector<helix::MacroParam> params() {
        auto parsed = helix::parse_macro_params(kParamsTemplate);
        REQUIRE(parsed.size() == 2);
        return parsed;
    }

    lv_obj_t* widget(const char* name) const {
        lv_obj_t* found = lv_obj_find_by_name(modal.get_root(), name);
        REQUIRE(found != nullptr);
        return found;
    }

    /// Every field's text, in the order the fields are laid out.
    std::vector<std::string> field_texts() const {
        std::vector<std::string> texts;
        lv_obj_t* list = widget("param_list");
        const uint32_t count = lv_obj_get_child_count(list);
        for (uint32_t i = 0; i < count; ++i) {
            lv_obj_t* input =
                lv_obj_find_by_name(lv_obj_get_child(list, static_cast<int32_t>(i)), "field_input");
            REQUIRE(input != nullptr);
            texts.emplace_back(lv_textarea_get_text(input));
        }
        return texts;
    }

    /// What a finger produces: the switch flips its own CHECKED state, then the
    /// handler runs off the resulting value_changed.
    void tap(lv_obj_t* toggle) {
        if (lv_obj_has_state(toggle, LV_STATE_CHECKED)) {
            lv_obj_remove_state(toggle, LV_STATE_CHECKED);
        } else {
            lv_obj_add_state(toggle, LV_STATE_CHECKED);
        }
        lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
        process_lvgl(20);
    }

    helix::MacroParamOverlay modal;
    int saves = 0;
    int runs = 0;
    helix::MacroParamDefaultRecord saved_record;
    helix::MacroParamResult run_result;

  private:
    bool prev_animations_ = true;
};

TEST_CASE_METHOD(SaveModeFixture, "Save mode and run mode each show their own title and buttons",
                 "[macro][macro_params][macro_param_defaults_modal]") {
    const bool save = GENERATE(true, false);
    CAPTURE(save);
    save ? show_defaults({}) : show_run();

    for (const char* name : {"btn_save", "save_extras"}) {
        INFO(name);
        CHECK(lv_obj_is_hidden(widget(name)) == !save);
    }
    CHECK(lv_obj_is_hidden(widget("btn_run")) == save);
    lv_subject_t* title = lv_xml_get_subject(nullptr, "macro_param_title");
    REQUIRE(title != nullptr);
    CHECK(std::string(lv_subject_get_string(title)) == (save ? "Default Parameters" : "Run Macro"));
}

TEST_CASE_METHOD(SaveModeFixture,
                 "The free-form run prompt names its macro and runs only KEY=VALUE text",
                 "[macro][macro_params][macro_param_defaults_modal]") {
    show_unknown_run({{"PURGE", "1"}});
    CHECK(std::string(lv_label_get_text(widget("macro_name_label"))) == "PY_LOAD");
    CHECK(field_texts() == std::vector<std::string>{"PURGE=1"});

    lv_textarea_set_text(widget("field_input"), "PURGE=1 wipe");
    press("btn_run");
    process_lvgl(20);
    CHECK(runs == 0);
    REQUIRE(modal.get_root() != nullptr);

    lv_textarea_set_text(widget("field_input"), "PURGE=1");
    press("btn_run");
    process_lvgl(20);
    CHECK(runs == 1);
    CHECK(run_result.params == ParamValues{{"PURGE", "1"}});
}

TEST_CASE_METHOD(SaveModeFixture, "An edited field and a toggled Ask both reach the saved record",
                 "[macro][macro_params][macro_param_defaults_modal]") {
    show_defaults({{"TEMP", "210"}, {"SPEED", "40"}});
    CHECK(field_texts() == std::vector<std::string>{"210", "40"});

    lv_obj_t* ask = widget("ask_row");
    REQUIRE(lv_obj_has_state(lv_obj_find_by_name(ask, "toggle"), LV_STATE_CHECKED));
    tap(lv_obj_find_by_name(ask, "toggle"));

    lv_textarea_set_text(widget("field_input"), "220");
    // An emptied field is not saved as a value.
    lv_obj_t* second = lv_obj_get_child(widget("param_list"), 1);
    lv_textarea_set_text(lv_obj_find_by_name(second, "field_input"), "");

    press("btn_save");
    process_lvgl(20);

    CHECK(saves == 1);
    CHECK(runs == 0);
    CHECK(saved_record.values == ParamValues{{"TEMP", "220"}});
    CHECK_FALSE(saved_record.ask_for_params);
}

TEST_CASE_METHOD(SaveModeFixture, "Backing out of the panel answers nothing",
                 "[macro][macro_params][macro_param_defaults_modal][dismiss]") {
    show_run();
    helix::nav::go_back();
    UITest::advance_ms(200);
    CHECK(runs == 0);
    CHECK(modal.get_root() == nullptr);

    // The dropped callback does not come back with the next open.
    modal.show_for_macro(lv_screen_active(), "OTHER", params(), nullptr);
    settle_open();
    press("btn_run");
    UITest::advance_ms(200);
    CHECK(runs == 0);
}

TEST_CASE_METHOD(SaveModeFixture, "An UNKNOWN macro's saved values prefill one free-form field",
                 "[macro][macro_params][macro_param_defaults_modal]") {
    show_unknown_defaults({{"PURGE", "1"}, {"LANE", "lane2"}}, /*ask=*/false);

    CHECK(field_texts() == std::vector<std::string>{"LANE=lane2 PURGE=1"});
    CHECK_FALSE(lv_obj_is_hidden(widget("save_extras")));
    CHECK_FALSE(
        lv_obj_has_state(lv_obj_find_by_name(widget("ask_row"), "toggle"), LV_STATE_CHECKED));
}

TEST_CASE_METHOD(SaveModeFixture, "Free-form text saves its pairs, once it is all KEY=VALUE",
                 "[macro][macro_params][macro_param_defaults_modal]") {
    show_unknown_defaults({{"PURGE", "1"}});

    lv_textarea_set_text(widget("field_input"), "PURGE=1 wipe");
    press("btn_save");
    process_lvgl(20);
    CHECK(saves == 0);
    // Still open, so the user can fix what they typed.
    REQUIRE(modal.get_root() != nullptr);
    CHECK(field_texts() == std::vector<std::string>{"PURGE=1 wipe"});

    lv_textarea_set_text(widget("field_input"), "purge=1  Lane=lane2 SKIP=");
    press("btn_save");
    process_lvgl(20);
    CHECK(saves == 1);
    CHECK(runs == 0);
    CHECK(saved_record.values == ParamValues{{"LANE", "lane2"}, {"PURGE", "1"}});
    CHECK(saved_record.ask_for_params);
}

using namespace helix;
using json = nlohmann::json;

// Real K1C M106 macro (simplified)
static const char* kK1cM106Macro = R"(
{% set fans = printer["gcode_macro PRINTER_PARAM"].fans|int %}
{% set fan = 0 %}
{% set value = 0 %}
{% if params.P is defined %}
{% set tmp = params.P|int %}
{% if tmp < fans %}
{% set fan = tmp %}
{% endif %}
{% endif %}
{% if params.S is defined %}
{% set tmp = params.S|float %}
{% else %}
{% set tmp = 255 %}
{% endif %}
{% if tmp > 0 %}
{% if fan == 0 %}
{% set value = (255 - printer["gcode_macro PRINTER_PARAM"].fan0_min) / 255 * tmp %}
SET_PIN PIN=fan0 VALUE={value|int}
{% elif fan == 2 %}
{% set value = (255 - printer["gcode_macro PRINTER_PARAM"].fan2_min) / 255 * tmp %}
SET_PIN PIN=fan2 VALUE={value|int}
{% endif %}
{% endif %}
)";

static const char* kK1cM107Macro = R"(
{% set fans = printer["gcode_macro PRINTER_PARAM"].fans|int %}
{% if params.P is defined %}
{% if params.P|int < fans %}
SET_PIN PIN=fan{params.P|int} VALUE=0
{% else %}
SET_PIN PIN=fan0 VALUE=0
{% endif %}
{% else %}
SET_PIN PIN=fan0 VALUE=0
SET_PIN PIN=fan2 VALUE=0
{% endif %}
)";

static const char* kK1cM141Macro = R"(
{% if 'S' in params|upper %}
{% if printer["temperature_fan chamber_fan"].speed > 0.0 %}
SET_PIN PIN=fan1 VALUE=255
{% else %}
SET_PIN PIN=fan1 VALUE=0
{% endif %}
{% if params.S|int > 0 %}
SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=chamber_fan TARGET={params.S|default(35)}
{% else %}
SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=chamber_fan TARGET=35
{% endif %}
{% endif %}
)";

TEST_CASE("MacroFanAnalyzer: extracts fan indices from M106 macro", "[macro_fan_analyzer]") {
    json config;
    config["gcode_macro m106"]["gcode"] = kK1cM106Macro;
    config["gcode_macro m107"]["gcode"] = kK1cM107Macro;

    MacroFanAnalyzer analyzer;
    auto result = analyzer.analyze(config);

    REQUIRE(result.fan_indices.count("output_pin fan0") == 1);
    CHECK(result.fan_indices["output_pin fan0"] == 0);
    REQUIRE(result.fan_indices.count("output_pin fan2") == 1);
    CHECK(result.fan_indices["output_pin fan2"] == 2);
}

TEST_CASE("MacroFanAnalyzer: extracts role hints from M141 macro", "[macro_fan_analyzer]") {
    json config;
    config["gcode_macro m141"]["gcode"] = kK1cM141Macro;

    MacroFanAnalyzer analyzer;
    auto result = analyzer.analyze(config);

    REQUIRE(result.role_hints.count("output_pin fan1") == 1);
    CHECK(result.role_hints["output_pin fan1"] == "Chamber Exhaust");
}

using helix::MacroParamCache;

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

// The store of a macro's saved default parameters and its "Ask for parameters" toggle. Records sit
// under the active printer's settings, keyed by the macro's lowercase name. An empty value means
// "use the macro's own default" and is never stored.

using helix::MacroParamDefaults;
using Values = std::map<std::string, std::string>;

TEST_CASE_METHOD(HelixTestFixture, "what a saved record reads back, and clear removes only it",
                 "[macro][defaults]") {
    helix::Config::get_instance()->reset_to_defaults();
    auto& store = MacroParamDefaults::instance();

    struct Row {
        const char* macro;
        Values first; // saved before, then replaced
        Values saved;
        bool ask;
        Values read;
    };
    const Row rows[] = {
        {"EMPTY_STRING", {}, {{"TEMP", "210"}, {"SPEED", ""}}, true, {{"TEMP", "210"}}},
        {"CLEARED", {{"TEMP", "210"}}, {}, true, {}}, // the record is removed
        {"NEVER_ASK", {}, {}, false, {}},             // everything at its own default persists
    };
    for (const auto& row : rows) {
        INFO(row.macro);
        if (!row.first.empty()) {
            store.set(row.macro, {row.first, true});
        }
        store.set(row.macro, {row.saved, row.ask});
        const auto back = store.get(row.macro);
        CHECK(back.values == row.read);
        CHECK(back.ask_for_params == row.ask);
    }

    store.clear("empty_string");
    CHECK(store.get("EMPTY_STRING").values.empty());
    CHECK_FALSE(store.get("NEVER_ASK").ask_for_params);
}

using helix::macro_param_placeholder;
using helix::MacroDefaultKind;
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
