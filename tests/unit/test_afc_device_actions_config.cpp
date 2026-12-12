// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_device_actions_config.cpp
 * @brief Unit tests for AFC config-backed device actions (Phase 3)
 *
 * Tests for AFC configuration file integration with device actions:
 * - Hub & Cutter settings (from AFC.cfg)
 * - Tip Forming settings (from AFC_Macro_Vars.cfg)
 * - Purge & Wipe settings (from AFC.cfg [AFC] poop/wipe + [AFC_poop] purge_length)
 * - Purge/wipe toggles via G-code (AFC_TOGGLE_MACRO)
 * - Tip forming section visibility based on TipMethod
 */

#include "../lvgl_test_fixture.h"
#include "afc_config_manager.h"
#include "ams_backend_afc.h"
#include "ams_types.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "test_helpers/afc_test_access.h"

#include <algorithm>
#include <any>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

// Sample AFC.cfg content for tests — includes [AFC] poop/wipe and [AFC_poop] purge_length
static const char* kSampleAfcCfg = R"(
[AFC]
tool_start: direct
poop: True
wipe: False

[AFC_poop]
purge_length: 100

[AFC_hub Turtle_1]
cut: True
cut_dist: 42.5
afc_bowden_length: 450
assisted_retract: False
)";

// Sample AFC_Macro_Vars.cfg content for tests
static const char* kSampleMacroVarsCfg = R"(
[gcode_macro AFC_MacroVars]
variable_ramming_volume: 20
variable_unloading_speed_start: 80
variable_cooling_tube_length: 15
variable_cooling_tube_retraction: 35
)";

namespace helix {

/**
 * @brief Test helper to access AmsBackendAfc private config members
 */
class AmsBackendAfcConfigHelper {
  public:
    static void set_configs_loaded(AmsBackendAfc& backend, bool loaded) {
        AfcTestAccess::configs_loaded(backend) = loaded;
    }

    static AfcConfigManager* get_afc_config(AmsBackendAfc& backend) {
        return AfcTestAccess::afc_config(backend).get();
    }

    static AfcConfigManager* get_macro_vars_config(AmsBackendAfc& backend) {
        return AfcTestAccess::macro_vars_config(backend).get();
    }

    static void create_configs(AmsBackendAfc& backend) {
        AfcTestAccess::afc_config(backend) = std::make_unique<AfcConfigManager>(nullptr);
        AfcTestAccess::macro_vars_config(backend) = std::make_unique<AfcConfigManager>(nullptr);
    }

    static void load_test_configs(AmsBackendAfc& backend) {
        create_configs(backend);
        AfcTestAccess::afc_config(backend)->load_from_string(kSampleAfcCfg, "AFC/AFC.cfg");
        AfcTestAccess::macro_vars_config(backend)->load_from_string(kSampleMacroVarsCfg,
                                                                    "AFC/AFC_Macro_Vars.cfg");
        AfcTestAccess::configs_loaded(backend) = true;
    }

    static void set_tip_method(AmsBackendAfc& backend, TipMethod method) {
        AfcTestAccess::system_info(backend).tip_method = method;
    }

    static void set_forms_tip(AmsBackendAfc& backend) {
        AfcTestAccess::set_forms_tip(backend);
    }
};
} // namespace helix

// Helper to find action by ID
static const DeviceAction* find_action(const std::vector<DeviceAction>& actions,
                                       const std::string& id) {
    auto it = std::find_if(actions.begin(), actions.end(),
                           [&id](const DeviceAction& a) { return a.id == id; });
    return it != actions.end() ? &(*it) : nullptr;
}

// Helper to find section by ID
static const DeviceSection* find_section(const std::vector<DeviceSection>& sections,
                                         const std::string& id) {
    auto it = std::find_if(sections.begin(), sections.end(),
                           [&id](const DeviceSection& s) { return s.id == id; });
    return it != sections.end() ? &(*it) : nullptr;
}

// =============================================================================
// Device Sections Tests
// =============================================================================

TEST_CASE("Device sections with no tip method known hide tip_forming",
          "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);

    // No tip method is known before AFC.cfg loads, so tip_forming is filtered out
    auto sections = backend.get_device_sections();

    SECTION("toolhead section present") {
        auto* toolhead = find_section(sections, "toolhead");
        REQUIRE(toolhead != nullptr);
        CHECK(toolhead->label == "Toolhead");
        CHECK(toolhead->display_order == 2);
    }

    SECTION("hub section present") {
        auto* hub = find_section(sections, "hub");
        REQUIRE(hub != nullptr);
        CHECK(hub->label == "Hub & Cutter");
        CHECK(hub->display_order == 4);
    }

    SECTION("tip_forming section hidden while no tip method is known") {
        auto* tip = find_section(sections, "tip_forming");
        CHECK(tip == nullptr);
    }

    SECTION("purge section present") {
        auto* purge = find_section(sections, "purge");
        REQUIRE(purge != nullptr);
        CHECK(purge->label == "Purge & Wipe");
        CHECK(purge->display_order == 6);
    }

    SECTION("original sections still present (renamed: calibration+led -> setup)") {
        CHECK(find_section(sections, "setup") != nullptr);
        CHECK(find_section(sections, "speed") != nullptr);
        CHECK(find_section(sections, "maintenance") != nullptr);
    }

    SECTION("config section not present") {
        CHECK(find_section(sections, "config") == nullptr);
    }
}

TEST_CASE("Device sections show tip_forming when AFC forms tips",
          "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::set_forms_tip(backend);

    auto sections = backend.get_device_sections();

    SECTION("tip_forming section visible") {
        auto* tip = find_section(sections, "tip_forming");
        REQUIRE(tip != nullptr);
        CHECK(tip->label == "Tip Forming");
        CHECK(tip->display_order == 5);
    }

    SECTION("other sections still present") {
        CHECK(find_section(sections, "hub") != nullptr);
        CHECK(find_section(sections, "purge") != nullptr);
        CHECK(find_section(sections, "setup") != nullptr);
    }
}

// =============================================================================
// Hub Actions Tests
// =============================================================================

TEST_CASE("Hub actions present when config loaded", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::load_test_configs(backend);

    auto actions = backend.get_device_actions();

    SECTION("hub_cut_enabled is a toggle with correct value") {
        auto* action = find_action(actions, "hub_cut_enabled");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::TOGGLE);
        CHECK(action->section == "hub");
        CHECK(action->enabled == true);
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<bool>(action->current_value) == true);
    }

    SECTION("hub_cut_dist is a slider with correct value") {
        auto* action = find_action(actions, "hub_cut_dist");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::SLIDER);
        CHECK(action->section == "hub");
        CHECK(action->enabled == true);
        CHECK(action->unit == "mm");
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(42.5f));
    }

    SECTION("hub_bowden_length is a slider with correct value") {
        auto* action = find_action(actions, "hub_bowden_length");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::SLIDER);
        CHECK(action->section == "hub");
        CHECK(action->enabled == true);
        CHECK(action->unit == "mm");
        CHECK(action->min_value == Catch::Approx(100.0f));
        CHECK(action->max_value == Catch::Approx(2000.0f));
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(450.0f));
    }

    SECTION("assisted_retract is a toggle with correct value") {
        auto* action = find_action(actions, "assisted_retract");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::TOGGLE);
        CHECK(action->section == "hub");
        CHECK(action->enabled == true);
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<bool>(action->current_value) == false);
    }
}

TEST_CASE("Hub actions disabled when config not loaded", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    // Do NOT load configs — configs_loaded_ remains false

    auto actions = backend.get_device_actions();

    SECTION("hub_cut_enabled is disabled") {
        auto* action = find_action(actions, "hub_cut_enabled");
        REQUIRE(action != nullptr);
        CHECK(action->enabled == false);
        CHECK(action->disable_reason == "Loading configuration...");
    }

    SECTION("hub_cut_dist is disabled") {
        auto* action = find_action(actions, "hub_cut_dist");
        REQUIRE(action != nullptr);
        CHECK(action->enabled == false);
        CHECK(action->disable_reason == "Loading configuration...");
    }

    SECTION("hub_bowden_length is disabled") {
        auto* action = find_action(actions, "hub_bowden_length");
        REQUIRE(action != nullptr);
        CHECK(action->enabled == false);
    }

    SECTION("assisted_retract is disabled") {
        auto* action = find_action(actions, "assisted_retract");
        REQUIRE(action != nullptr);
        CHECK(action->enabled == false);
    }
}

namespace {

/// A backend whose AFC.cfg and AFC_Macro_Vars.cfg were fetched from a mock printer.
struct ConfigFetchFixture : LVGLTestFixture {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    AmsBackendAfc backend{nullptr, nullptr};

    ConfigFetchFixture() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        // A config root holding other files: AFC's own answer 404.
        api->transfers_mock().set_config_files({{"printer.cfg", "[printer]\n"}});
    }

    std::vector<DeviceAction> fetch() {
        for (auto* slot :
             {&AfcTestAccess::afc_config(backend), &AfcTestAccess::macro_vars_config(backend)}) {
            *slot = std::make_unique<AfcConfigManager>(api.get());
        }
        AfcTestAccess::afc_config(backend)->load("AFC/AFC.cfg", nullptr);
        AfcTestAccess::macro_vars_config(backend)->load("AFC/AFC_Macro_Vars.cfg", nullptr);
        AmsBackendAfcConfigHelper::set_configs_loaded(backend, true);
        return backend.get_device_actions();
    }

    [[nodiscard]] size_t downloads_of(const std::string& path) const {
        const auto& all = api->transfers_mock().config_downloads();
        return static_cast<size_t>(std::count(all.begin(), all.end(), path));
    }
};

constexpr const char* kConfigBackedIds[] = {
    "hub_cut_enabled", "hub_cut_dist", "hub_bowden_length", "assisted_retract",
    "purge_enabled",   "purge_length", "brush_enabled"};

} // namespace

TEST_CASE_METHOD(ConfigFetchFixture, "A printer with no AFC.cfg drops the settings it would hold",
                 "[ams][afc][device_actions][config]") {
    // COSMOS keeps AFC's config read-only beside Klipper's: the fetch finds no file.
    const auto actions = fetch();

    CHECK(downloads_of("AFC/AFC.cfg") == 1);
    size_t present = 0;
    for (const char* id : kConfigBackedIds) {
        present += find_action(actions, id) != nullptr ? 1 : 0;
    }
    CHECK(present == 0);
    // Actions that need no config file stay.
    CHECK(find_action(actions, "calibration_wizard") != nullptr);
}

TEST_CASE_METHOD(ConfigFetchFixture,
                 "A failed AFC.cfg fetch is retried once, then its settings say so",
                 "[ams][afc][device_actions][config]") {
    for (const char* path : {"AFC/AFC.cfg", "AFC/AFC_Macro_Vars.cfg"}) {
        api->transfers_mock().set_config_file_error(path,
                                                    MoonrakerError::timeout("download_file", 5000));
    }
    const auto actions = fetch();

    CHECK(downloads_of("AFC/AFC.cfg") == 2);
    const auto* purge = find_action(actions, "purge_length");
    REQUIRE(purge != nullptr);
    CHECK_FALSE(purge->enabled);
    CHECK(purge->disable_reason == "Could not read the AFC config");
}

TEST_CASE("Device sections show tip_forming when AFC both cuts and forms tips",
          "[ams][afc][device_actions][config][tip_method]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::create_configs(backend);
    AfcTestAccess::afc_config(backend)->load_from_string("[AFC]\ntool_cut: True\nform_tip: True\n",
                                                         "AFC/AFC.cfg");
    AfcTestAccess::update_tip_method_from_config(backend);

    // do_tool_cut_tip_form() forms the tip after the cut, so its settings apply.
    CHECK(find_section(backend.get_device_sections(), "tip_forming") != nullptr);
    CHECK(find_action(backend.get_device_actions(), "ramming_volume") != nullptr);
}

// =============================================================================
// Tip Forming Actions Tests
// =============================================================================

TEST_CASE("Tip forming actions read macro vars", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::load_test_configs(backend);
    // Tip forming actions are exposed only while tip forming is the active
    // method — the same condition that shows the tip_forming section.
    AmsBackendAfcConfigHelper::set_forms_tip(backend);

    auto actions = backend.get_device_actions();

    SECTION("ramming_volume reads correct value") {
        auto* action = find_action(actions, "ramming_volume");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::SLIDER);
        CHECK(action->section == "tip_forming");
        CHECK(action->enabled == true);
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(20.0f));
    }

    SECTION("unloading_speed_start reads correct value") {
        auto* action = find_action(actions, "unloading_speed_start");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::SLIDER);
        CHECK(action->unit == "mm/s");
        CHECK(action->max_value == Catch::Approx(200.0f));
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(80.0f));
    }

    SECTION("cooling_tube_length reads correct value") {
        auto* action = find_action(actions, "cooling_tube_length");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::SLIDER);
        CHECK(action->unit == "mm");
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(15.0f));
    }

    SECTION("cooling_tube_retraction reads correct value") {
        auto* action = find_action(actions, "cooling_tube_retraction");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::SLIDER);
        CHECK(action->unit == "mm");
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(35.0f));
    }
}

// =============================================================================
// Purge Actions Tests — now read from afc_config_ [AFC] and [AFC_poop]
// =============================================================================

TEST_CASE("Purge actions read from AFC config", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::load_test_configs(backend);

    auto actions = backend.get_device_actions();

    SECTION("purge_enabled reads poop from [AFC] section") {
        auto* action = find_action(actions, "purge_enabled");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::TOGGLE);
        CHECK(action->section == "purge");
        CHECK(action->enabled == true);
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<bool>(action->current_value) == true);
    }

    SECTION("purge_length reads from [AFC_poop] section") {
        auto* action = find_action(actions, "purge_length");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::SLIDER);
        CHECK(action->unit == "mm");
        CHECK(action->max_value == Catch::Approx(200.0f));
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<float>(action->current_value) == Catch::Approx(100.0f));
    }

    SECTION("brush_enabled reads wipe from [AFC] section") {
        auto* action = find_action(actions, "brush_enabled");
        REQUIRE(action != nullptr);
        CHECK(action->type == ActionType::TOGGLE);
        CHECK(action->section == "purge");
        REQUIRE(action->current_value.has_value());
        CHECK(std::any_cast<bool>(action->current_value) == false);
    }
}

// =============================================================================
// Execute Hub Toggle Tests
// =============================================================================

TEST_CASE("Execute hub toggle modifies config", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::load_test_configs(backend);

    SECTION("toggle hub_cut_enabled to false") {
        auto result = backend.execute_device_action("hub_cut_enabled", std::any(false));
        CHECK(result.success());

        // Verify config was modified
        auto* cfg = AmsBackendAfcConfigHelper::get_afc_config(backend);
        REQUIRE(cfg != nullptr);
        CHECK(cfg->parser().get_bool("AFC_hub Turtle_1", "cut", true) == false);
        CHECK(cfg->has_unsaved_changes());
    }

    SECTION("toggle assisted_retract to true") {
        auto result = backend.execute_device_action("assisted_retract", std::any(true));
        CHECK(result.success());

        auto* cfg = AmsBackendAfcConfigHelper::get_afc_config(backend);
        REQUIRE(cfg != nullptr);
        CHECK(cfg->parser().get_bool("AFC_hub Turtle_1", "assisted_retract", false) == true);
        CHECK(cfg->has_unsaved_changes());
    }
}

// =============================================================================
// Execute Macro Var Slider Tests
// =============================================================================

TEST_CASE("Execute macro var slider modifies config", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::load_test_configs(backend);
    // The tip-forming sliders are offered, and so run, only while tip forming is the method.
    AmsBackendAfcConfigHelper::set_forms_tip(backend);

    SECTION("change ramming_volume") {
        auto result = backend.execute_device_action("ramming_volume", std::any(45.0f));
        CHECK(result.success());

        auto* cfg = AmsBackendAfcConfigHelper::get_macro_vars_config(backend);
        REQUIRE(cfg != nullptr);
        CHECK(cfg->parser().get_float("gcode_macro AFC_MacroVars", "variable_ramming_volume",
                                      0.0f) == Catch::Approx(45.0f));
        CHECK(cfg->has_unsaved_changes());
    }

    SECTION("change purge_length edits afc_config_ AFC_poop section") {
        auto result = backend.execute_device_action("purge_length", std::any(150.0f));
        CHECK(result.success());

        auto* cfg = AmsBackendAfcConfigHelper::get_afc_config(backend);
        REQUIRE(cfg != nullptr);
        CHECK(cfg->parser().get_float("AFC_poop", "purge_length", 0.0f) == Catch::Approx(150.0f));
    }

    SECTION("purge_enabled sends G-code (always succeeds without config)") {
        // purge_enabled now uses AFC_TOGGLE_MACRO G-code, not config edits
        auto result = backend.execute_device_action("purge_enabled", std::any(false));
        CHECK(result.success());
    }

    SECTION("brush_enabled sends G-code (always succeeds without config)") {
        // brush_enabled now uses AFC_TOGGLE_MACRO G-code, not config edits
        auto result = backend.execute_device_action("brush_enabled", std::any(true));
        CHECK(result.success());
    }
}

// =============================================================================
// Config Values Match Parser Tests
// =============================================================================

TEST_CASE("Config sections show correct values from parser", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::create_configs(backend);
    // The macro-var SECTION below reads tip forming actions, exposed only
    // while tip forming is the active method.
    AmsBackendAfcConfigHelper::set_forms_tip(backend);

    // Load custom config with different values
    const char* custom_afc = R"(
[AFC]
poop: False
wipe: True

[AFC_poop]
purge_length: 120

[AFC_hub MyHub]
cut: False
cut_dist: 75.0
afc_bowden_length: 600
assisted_retract: True
)";

    const char* custom_macros = R"(
[gcode_macro AFC_MacroVars]
variable_ramming_volume: 55
variable_unloading_speed_start: 120
variable_cooling_tube_length: 25
variable_cooling_tube_retraction: 40
)";

    AmsBackendAfcConfigHelper::get_afc_config(backend)->load_from_string(custom_afc, "AFC/AFC.cfg");
    AmsBackendAfcConfigHelper::get_macro_vars_config(backend)->load_from_string(
        custom_macros, "AFC/AFC_Macro_Vars.cfg");
    AmsBackendAfcConfigHelper::set_configs_loaded(backend, true);

    auto actions = backend.get_device_actions();

    SECTION("hub values reflect custom config") {
        auto* cut = find_action(actions, "hub_cut_enabled");
        REQUIRE(cut != nullptr);
        CHECK(std::any_cast<bool>(cut->current_value) == false);

        auto* dist = find_action(actions, "hub_cut_dist");
        REQUIRE(dist != nullptr);
        CHECK(std::any_cast<float>(dist->current_value) == Catch::Approx(75.0f));

        auto* bowden = find_action(actions, "hub_bowden_length");
        REQUIRE(bowden != nullptr);
        CHECK(std::any_cast<float>(bowden->current_value) == Catch::Approx(600.0f));

        auto* retract = find_action(actions, "assisted_retract");
        REQUIRE(retract != nullptr);
        CHECK(std::any_cast<bool>(retract->current_value) == true);
    }

    SECTION("macro var values reflect custom config") {
        auto* ramming = find_action(actions, "ramming_volume");
        REQUIRE(ramming != nullptr);
        CHECK(std::any_cast<float>(ramming->current_value) == Catch::Approx(55.0f));

        auto* speed = find_action(actions, "unloading_speed_start");
        REQUIRE(speed != nullptr);
        CHECK(std::any_cast<float>(speed->current_value) == Catch::Approx(120.0f));

        auto* tube_len = find_action(actions, "cooling_tube_length");
        REQUIRE(tube_len != nullptr);
        CHECK(std::any_cast<float>(tube_len->current_value) == Catch::Approx(25.0f));

        auto* tube_ret = find_action(actions, "cooling_tube_retraction");
        REQUIRE(tube_ret != nullptr);
        CHECK(std::any_cast<float>(tube_ret->current_value) == Catch::Approx(40.0f));
    }

    SECTION("purge values reflect custom AFC config") {
        auto* purge_en = find_action(actions, "purge_enabled");
        REQUIRE(purge_en != nullptr);
        CHECK(std::any_cast<bool>(purge_en->current_value) == false);

        auto* purge_len = find_action(actions, "purge_length");
        REQUIRE(purge_len != nullptr);
        CHECK(std::any_cast<float>(purge_len->current_value) == Catch::Approx(120.0f));

        auto* brush = find_action(actions, "brush_enabled");
        REQUIRE(brush != nullptr);
        CHECK(std::any_cast<bool>(brush->current_value) == true);
    }
}

// =============================================================================
// Error Handling Tests
// =============================================================================

TEST_CASE("Config actions fail gracefully when config not loaded",
          "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    // Configs not loaded

    SECTION("hub toggle fails") {
        auto result = backend.execute_device_action("hub_cut_enabled", std::any(true));
        CHECK_FALSE(result.success());
    }

    SECTION("macro var slider fails") {
        auto result = backend.execute_device_action("ramming_volume", std::any(30.0f));
        CHECK_FALSE(result.success());
    }

    SECTION("purge and brush toggles wait for the config that holds their state") {
        // They are offered disabled until it loads, so the gate refuses them.
        CHECK_FALSE(backend.execute_device_action("purge_enabled", std::any(true)).success());
        CHECK_FALSE(backend.execute_device_action("brush_enabled", std::any(false)).success());
    }

    SECTION("purge_length fails without config") {
        auto result = backend.execute_device_action("purge_length", std::any(50.0f));
        CHECK_FALSE(result.success());
    }
}

TEST_CASE("Hub slider action modifies config", "[ams][afc][device_actions][config]") {
    AmsBackendAfc backend(nullptr, nullptr);
    AmsBackendAfcConfigHelper::load_test_configs(backend);

    SECTION("change hub_cut_dist") {
        auto result = backend.execute_device_action("hub_cut_dist", std::any(65.0f));
        CHECK(result.success());

        auto* cfg = AmsBackendAfcConfigHelper::get_afc_config(backend);
        REQUIRE(cfg != nullptr);
        CHECK(cfg->parser().get_float("AFC_hub Turtle_1", "cut_dist", 0.0f) ==
              Catch::Approx(65.0f));
        CHECK(cfg->has_unsaved_changes());
    }

    SECTION("change hub_bowden_length") {
        auto result = backend.execute_device_action("hub_bowden_length", std::any(800.0f));
        CHECK(result.success());

        auto* cfg = AmsBackendAfcConfigHelper::get_afc_config(backend);
        REQUIRE(cfg != nullptr);
        CHECK(cfg->parser().get_float("AFC_hub Turtle_1", "afc_bowden_length", 0.0f) ==
              Catch::Approx(800.0f));
        CHECK(cfg->has_unsaved_changes());
    }
}

TEST_CASE("AFC tip method follows AFC.cfg, and is none when it does not load",
          "[ams][afc][device_actions][config][tip_method]") {
    AmsBackendAfc backend(nullptr, nullptr);
    CHECK(backend.get_system_info().tip_method == TipMethod::NONE); // before AFC.cfg

    struct Case {
        const char* name;
        const char* cfg;
        TipMethod want;
    };
    const Case cases[] = {
        {"tool_cut", "[AFC]\ntool_cut: True\nform_tip: False\n", TipMethod::CUT},
        {"hub cut", "[AFC]\ntool_cut: False\n[AFC_hub Turtle_1]\ncut: True\n", TipMethod::CUT},
        {"form_tip", "[AFC]\ntool_cut: False\nform_tip: True\n", TipMethod::TIP_FORM},
        {"cut wins over form_tip", "[AFC]\ntool_cut: True\nform_tip: True\n", TipMethod::CUT},
        {"both off", "[AFC]\ntool_cut: False\nform_tip: False\n", TipMethod::NONE},
    };
    for (const Case& c : cases) {
        AmsBackendAfcConfigHelper::set_tip_method(backend, TipMethod::CUT);
        AmsBackendAfcConfigHelper::create_configs(backend);
        AfcTestAccess::afc_config(backend)->load_from_string(c.cfg, "AFC/AFC.cfg");
        AfcTestAccess::update_tip_method_from_config(backend);
        CAPTURE(c.name);
        CHECK(backend.get_system_info().tip_method == c.want);
    }

    // A failed load: the method is unknown again.
    AmsBackendAfcConfigHelper::set_tip_method(backend, TipMethod::CUT);
    AmsBackendAfcConfigHelper::create_configs(backend);
    AfcTestAccess::update_tip_method_from_config(backend);
    CHECK(backend.get_system_info().tip_method == TipMethod::NONE);
}
