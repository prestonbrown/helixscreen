// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_manual_pull_prompt.h"
#include "ui_nav_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/filament_panel_macro_harness.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/gcode_recording_api.h"
#include "../test_helpers/material_settings_scope.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/preheat_widget_test_access.h"
#include "../test_helpers/scoped_shared_resource.h"
#include "../test_helpers/temp_graph_overlay_test_access.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_indx.h"
#include "ams_state.h"
#include "app_globals.h"
#include "filament_catalog.h"
#include "filament_op_heater.h"
#include "filament_op_router.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "material_settings_manager.h"
#include "mock/moonraker_client_mock_impl.h"
#include "preheat_widget.h"
#include "preset_materials.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_temperature_state.h"
#include "safety_settings_manager.h"
#include "settings_manager.h"
#include "standard_macros.h"
#include "temperature_controller.h"
#include "temperature_service.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

using PanelAccess = helix::ui::FilamentPanelTestAccess;
using WidgetAccess = helix::PreheatWidgetTestAccess;
using Scripts = std::vector<std::string>;
using Harness = helix::test::FilamentPanelMacroHarness;
using helix::test::MaterialSettingsScope;

enum class PreheatAction { FILAMENT_PRESET, SPOOL_PRESET, HOME_WIDGET, TEMP_GRAPH };

filament::MaterialOverride abs_override(std::optional<std::string> macro,
                                        std::optional<bool> handles_heating = std::nullopt) {
    filament::MaterialOverride result;
    result.nozzle_min = 250;
    result.nozzle_max = 250;
    result.bed_temp = 105;
    result.chamber_temp = 45;
    result.preheat_macro = std::move(macro);
    result.macro_handles_heating = handles_heating;
    return result;
}

// The printer defines the material macros these cases assign.
void discover_macros(Harness& h, std::vector<std::string> objects = {"extruder", "heater_bed"}) {
    objects.insert(objects.end(), {"gcode_macro HEAT_ABS", "gcode_macro HEAT_ASA"});
    helix::PrinterDiscovery hardware;
    hardware.parse_objects(nlohmann::json(objects));
    h.state.set_hardware(hardware);
}

// Target 0 makes the Home widget a preheat action, not Cool Down. Both the
// physical nozzle and its remembered prior target still exceed the preset.
void feed_hot_nozzle(Harness& h) {
    h.state.update_from_status({{"extruder", {{"temperature", 269.0}, {"target", 269.0}}}});
    h.state.update_from_status({{"extruder", {{"temperature", 269.0}, {"target", 0.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(h.state.temperature_state().get_active_extruder_last_nonzero_target() ==
            Catch::Approx(269.0));
    REQUIRE(lv_subject_get_int(h.state.temperature_state().get_active_extruder_temp_subject()) ==
            2690);
    REQUIRE(lv_subject_get_int(h.state.temperature_state().get_active_extruder_target_subject()) ==
            0);
    h.client.clear_gcode_script_history();
}

void press(PreheatAction action, Harness& h) {
    switch (action) {
    case PreheatAction::FILAMENT_PRESET:
        PanelAccess::handle_preset_button(*h.panel, 2);
        break;
    case PreheatAction::SPOOL_PRESET: {
        // The dynamic spool preset is offered when its material has no fixed button.
        helix::MaterialSettingsManager::instance().set_preset_material(2, "ASA");
        helix::SlotInfo spool;
        spool.material = "ABS";
        helix::AmsStateTestAccess::seed_external_spool(spool);
        PanelAccess::update_spool_preset(*h.panel);
        PanelAccess::handle_spool_preset_button(*h.panel);
        break;
    }
    case PreheatAction::HOME_WIDGET: {
        helix::PreheatWidget widget("preheat", h.state);
        widget.set_config({{"material_index", 2}});
        WidgetAccess::handle_apply(widget);
        break;
    }
    case PreheatAction::TEMP_GRAPH: {
        // The graph overlay's third preset button is the third material slot.
        TemperatureService service(h.state, &h.api);
        service.set_controller(get_temperature_controller());
        auto& overlay = get_global_temp_graph_overlay();
        TempGraphOverlayTestAccess::set_deps(overlay, &h.state, &service);
        TempGraphOverlayTestAccess::set_mode(overlay, TempGraphOverlay::Mode::Nozzle);
        TempGraphOverlayTestAccess::click_named("preset_3", lv_screen_active());
        TempGraphOverlayTestAccess::set_deps(overlay, nullptr, nullptr);
        break;
    }
    }
}

const Scripts kAbsTargets{"SET_HEATER_TEMPERATURE HEATER=extruder TARGET=250",
                          "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=105"};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Material preheat buttons run the macro, the targets or neither",
                 "[material_preheat][preheat][filament][2183][slow]") {
    // Slow: every button over every row, each on a fresh panel.
    const auto action = GENERATE(PreheatAction::FILAMENT_PRESET, PreheatAction::SPOOL_PRESET,
                                 PreheatAction::HOME_WIDGET, PreheatAction::TEMP_GRAPH);
    struct Row {
        const char* name;
        std::optional<std::string> macro;
        std::optional<bool> handles_heating;
        const char* job_state; // nullptr while idle
        bool macros_reported;
        Scripts sent;
        const char* notice; // nullptr for none checked
    };
    const Scripts additive{kAbsTargets[0], kAbsTargets[1], "HEAT_ABS"};
    const char* held = "Macro skipped while a job holds the printer";
    // A macro this printer lacks sends neither: heating without it is half the preset.
    const char* lacking = "Macro OTHER_PRINTER_HEAT_ABS is not on this printer, so the preset did "
                          "not run";
    const Row row = GENERATE_COPY(values<Row>({
        {"macro heats", "HEAT_ABS", true, nullptr, true, {"HEAT_ABS"}, nullptr},
        {"who heats unset", "HEAT_ABS", std::nullopt, nullptr, true, {"HEAT_ABS"}, nullptr},
        {"additive macro", "HEAT_ABS", false, nullptr, true, additive, nullptr},
        {"no macro", std::nullopt, std::nullopt, nullptr, true, kAbsTargets, nullptr},
        {"empty macro", "", std::nullopt, nullptr, true, kAbsTargets, nullptr},
        {"printing", "HEAT_ABS", true, "printing", true, kAbsTargets, held},
        {"paused", "HEAT_ABS", false, "paused", true, kAbsTargets, held},
        {"macro not on printer", "OTHER_PRINTER_HEAT_ABS", true, nullptr, true, {}, lacking},
        {"macros not reported", "HEAT_ABS", true, nullptr, false, {}, "Printer is not ready"},
    }));
    CAPTURE(static_cast<int>(action), row.name);
    MaterialSettingsScope settings;
    Harness h;
    if (row.macros_reported) {
        discover_macros(h);
    }
    helix_test::ScopedSharedResource<helix::TemperatureController> controller(
        std::make_shared<helix::TemperatureController>(h.state, &h.api));
    helix::MaterialSettingsManager::instance().set_override(
        "ABS", abs_override(row.macro, row.handles_heating));
    feed_hot_nozzle(h);
    if (row.job_state) {
        h.state.update_from_status(nlohmann::json{{"print_stats", {{"state", row.job_state}}}});
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(job_holds_machine(h.state.print_state().get_print_lifecycle()));
    }
    helix::test::ScopedNoticeCapture notices;

    press(action, h);

    CHECK(h.client.gcode_script_history() == row.sent);
    if (row.notice) {
        CHECK(notices.count(row.notice) == 1);
    }
    if (!row.macros_reported) {
        // The printer reports its objects, the macro among them: the same tap runs it.
        discover_macros(h);
        press(action, h);
        CHECK(h.client.gcode_script_history() == Scripts{"HEAT_ABS"});
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Reassigned branded presets keep their temperatures and material macro",
                 "[material_preheat][preheat][presets]") {
    // Every preset surface heats a branded slot to its product's temps.
    const auto action = GENERATE(PreheatAction::FILAMENT_PRESET, PreheatAction::HOME_WIDGET,
                                 PreheatAction::TEMP_GRAPH);
    const bool branded = GENERATE(true, false);
    CAPTURE(static_cast<int>(action), branded);
    MaterialSettingsScope settings;
    Harness h;
    discover_macros(h);
    helix_test::ScopedSharedResource<helix::TemperatureController> controller(
        std::make_shared<helix::TemperatureController>(h.state, &h.api));
    auto& manager = helix::MaterialSettingsManager::instance();
    manager.set_override("ABS", abs_override("WRONG_ABS_MACRO", false));
    manager.set_override("ASA", abs_override("HEAT_ASA", false));
    manager.set_preset_material(2, "ASA");
    helix::printer::EffectiveFilament product;
    product.id = "test:asa-product";
    product.brand = "Test Brand";
    product.name = "ASA Product";
    product.type = "ASA";
    product.nozzle_recommended = 255;
    product.bed_temp = 95;
    if (branded) {
        manager.set_preset_filament(2, product);
        REQUIRE(manager.get_preset_filament(2).has_value());
        REQUIRE(manager.get_preset_filament(2)->is_branded());
    }
    REQUIRE(helix::presets::name(2) == "ASA");

    press(action, h);

    const Scripts from_product{"SET_HEATER_TEMPERATURE HEATER=extruder TARGET=255",
                               "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=95", "HEAT_ASA"};
    const Scripts from_material{kAbsTargets[0], kAbsTargets[1], "HEAT_ASA"};
    CHECK(h.client.gcode_script_history() == (branded ? from_product : from_material));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Material presets heat the bed and chamber only while the setting is on",
                 "[material_preheat][preheat][chamber][preset_bed]") {
    const auto action = GENERATE(PreheatAction::FILAMENT_PRESET, PreheatAction::SPOOL_PRESET,
                                 PreheatAction::HOME_WIDGET, PreheatAction::TEMP_GRAPH);
    const bool heat_bed_and_chamber = GENERATE(true, false);
    CAPTURE(static_cast<int>(action), heat_bed_and_chamber);
    MaterialSettingsScope settings;
    auto& sm = helix::SettingsManager::instance();
    sm.init_subjects();
    const bool saved = sm.get_material_presets_heat_bed_and_chamber();
    sm.set_material_presets_heat_bed_and_chamber(heat_bed_and_chamber);
    Harness h;
    discover_macros(h);
    helix_test::ScopedSharedResource<helix::TemperatureController> controller(
        std::make_shared<helix::TemperatureController>(h.state, &h.api));
    helix::MaterialSettingsManager::instance().set_override("ABS", abs_override(std::nullopt));
    sm.set_chamber_heater_assignment("auto");
    discover_macros(h, {"extruder", "heater_bed", "heater_generic chamber_heater"});
    REQUIRE(controller.get().resolved_name(helix::HeaterType::Chamber) ==
            "heater_generic chamber_heater");
    feed_hot_nozzle(h);

    press(action, h);

    // ABS asks for a 45°C chamber. Off, the nozzle alone: the bed and the
    // chamber keep the targets they had.
    Scripts expected{kAbsTargets[0]};
    if (heat_bed_and_chamber) {
        expected.push_back(kAbsTargets[1]);
        expected.push_back("SET_HEATER_TEMPERATURE HEATER=chamber_heater TARGET=45");
    }
    CHECK(h.client.gcode_script_history() == expected);
    sm.set_material_presets_heat_bed_and_chamber(saved);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Home additive preheat honors selected or all tools before running its macro",
                 "[material_preheat][preheat][panel_widget]") {
    MaterialSettingsScope settings;
    Harness h;
    discover_macros(h);
    h.use_two_extruders();
    REQUIRE(ToolState::instance().has_multiple_extruders());
    helix_test::ScopedSharedResource<helix::TemperatureController> controller(
        std::make_shared<helix::TemperatureController>(h.state, &h.api));
    helix::MaterialSettingsManager::instance().set_override("ABS", abs_override("HEAT_ABS", false));
    helix::PreheatWidget widget("preheat", h.state);
    widget.set_config({{"material_index", 2}});
    const int tool_target = GENERATE(1, -1);
    CAPTURE(tool_target);
    WidgetAccess::set_tool_target(widget, tool_target);

    WidgetAccess::handle_apply(widget);

    Scripts expected{"SET_HEATER_TEMPERATURE HEATER=extruder1 TARGET=250",
                     "SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=105", "HEAT_ABS"};
    if (tool_target == -1) {
        expected.insert(expected.begin(), "SET_HEATER_TEMPERATURE HEATER=extruder TARGET=250");
    }
    CHECK(h.client.gcode_script_history() == expected);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Load and unload retain the previous filament's purge temperature",
                 "[material_preheat][preheat][filament][swap_preheat]") {
    const bool load = GENERATE(true, false);
    CAPTURE(load);
    MaterialSettingsScope settings;
    Harness h;
    discover_macros(h);
    helix_test::ScopedSharedResource<helix::TemperatureController> controller(
        std::make_shared<helix::TemperatureController>(h.state, &h.api));
    helix_test::ScopedSharedResource<helix::ui::FilamentOpHeater> heater(
        std::make_shared<helix::ui::FilamentOpHeater>(h.state));
    helix::MaterialSettingsManager::instance().set_override("ABS", abs_override("HEAT_ABS", true));
    helix::SafetySettingsManager::instance().set_allow_cold_extrude(false);
    h.set_safety_limits(170.0);
    h.state.update_from_status({{"extruder", {{"temperature", 25.0}, {"target", 269.0}}},
                                {"toolhead", {{"homed_axes", "xyz"}}}});
    h.state.update_from_status({{"extruder", {{"temperature", 25.0}, {"target", 0.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(h.state.temperature_state().get_active_extruder_last_nonzero_target() ==
            Catch::Approx(269.0));
    PanelAccess::set_selected_material(*h.panel, 2);
    h.client.clear_gcode_script_history();

    if (load) {
        PanelAccess::handle_load_button(*h.panel);
    } else {
        PanelAccess::handle_unload_button(*h.panel);
    }

    CHECK(h.client.gcode_script_history() ==
          Scripts{"SET_HEATER_TEMPERATURE HEATER=extruder TARGET=269"});
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A material's macro that times out on a busy printer reports no failure",
                 "[material_preheat][preheat][filament][2183]") {
    const bool printer_busy = GENERATE(true, false);
    CAPTURE(printer_busy);
    MaterialSettingsScope settings;
    Harness h;
    // The printer's busy flag is read from the process-wide state, as the
    // main-thread half of a failed send does.
    FreshPrinterState fresh;
    discover_macros(h);
    helix_test::ScopedSharedResource<helix::TemperatureController> controller(
        std::make_shared<helix::TemperatureController>(h.state, &h.api));
    helix::MaterialSettingsManager::instance().set_override("ABS", abs_override("HEAT_ABS", true));
    feed_hot_nozzle(h);
    if (printer_busy) {
        fresh.state.update_from_status(nlohmann::json{{"idle_timeout", {{"state", "Printing"}}}});
        helix::ui::UpdateQueue::instance().drain();
    }
    REQUIRE(
        lv_subject_get_int(fresh.state.calibration_state().get_idle_timeout_printing_subject()) ==
        (printer_busy ? 1 : 0));
    h.client.force_next_gcode_error(MoonrakerErrorType::TIMEOUT, "timed out", "HEAT_ABS");
    helix::test::ScopedNoticeCapture notices;

    press(PreheatAction::FILAMENT_PRESET, h);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(h.client.last_send_timeout_ms() == helix::IMoonrakerAPI::kPreStartMacroTimeoutMs);
    // The send took the forced timeout.
    CHECK_FALSE(h.client.impl().take_forced_gcode_error("HEAT_ABS").has_value());
    CHECK(notices.count_errors_ending_with(" failed") == (printer_busy ? 0u : 1u));
}

TEST_CASE_METHOD(HelixTestFixture,
                 "A material's macro is not sent again until its answer or refusal arrives",
                 "[material_preheat][preheat][filament][2183]") {
    filament::MaterialOverride abs = abs_override("HEAT_ABS", true);
    filament::MaterialOverride asa = abs_override("HEAT_ASA", true);
    helix::PrinterDiscovery hardware;
    hardware.parse_objects(
        nlohmann::json{"extruder", "gcode_macro HEAT_ABS", "gcode_macro HEAT_ASA"});
    const auto abs_plan = helix::plan_material_preheat(&abs, hardware, PrintState::Idle);
    const auto asa_plan = helix::plan_material_preheat(&asa, hardware, PrintState::Idle);
    int temperatures = 0;
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::test::GcodeRecordingApi api{client, get_printer_state()};
    helix::test::ScopedNoticeCapture notices;
    const auto run = [&](const helix::MaterialPreheatPlan& plan) {
        helix::execute_material_preheat(
            &api, plan, [&temperatures]() { ++temperatures; }, "[Test]", hardware);
    };
    // The answer waits as a running macro's does.
    api.hold_acks = true;

    run(abs_plan);
    run(abs_plan);
    CHECK(api.sent == Scripts{"HEAT_ABS"});
    // Another material's macro is not held by the one in flight.
    run(asa_plan);
    CHECK(api.sent == Scripts{"HEAT_ABS", "HEAT_ASA"});

    // Both answers arrive: each macro may be sent again.
    api.hold_acks = false;
    api.ack_held();
    helix::ui::UpdateQueue::instance().drain();
    api.sent.clear();
    // A refused send reports the failure and may be sent again.
    api.fail.insert("HEAT_ABS");
    run(abs_plan);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(notices.count_errors_ending_with(" failed") == 1);
    api.fail.clear();
    run(abs_plan);
    run(asa_plan);
    CHECK(api.sent == Scripts{"HEAT_ABS", "HEAT_ABS", "HEAT_ASA"});
    CHECK(temperatures == 0);
}

namespace {

/// The Filament panel over a cold nozzle it may not extrude from, with a heater for filament ops.
struct ColdNozzle {
    explicit ColdNozzle(const nlohmann::json& standard_objects = {"extruder"}) {
        helix::PrinterDiscovery hardware;
        hardware.parse_objects(standard_objects);
        StandardMacros::instance().reset();
        StandardMacros::instance().init(hardware);
        helix::SafetySettingsManager::instance().set_allow_cold_extrude(false);
        h.state.update_from_status({{"extruder", {{"temperature", 25.0}, {"target", 0.0}}},
                                    {"toolhead", {{"homed_axes", "xyz"}}}});
        helix::ui::UpdateQueue::instance().drain();
        h.client.clear_gcode_script_history();
    }

    void heat_to(double temp) {
        h.state.update_from_status({{"extruder", {{"temperature", temp}, {"target", temp}}}});
        helix::ui::UpdateQueue::instance().drain();
    }

    Harness h;
    helix_test::ScopedSharedResource<helix::TemperatureController> controller{
        std::make_shared<helix::TemperatureController>(h.state, &h.api)};
    helix_test::ScopedSharedResource<helix::ui::FilamentOpHeater> heater{
        std::make_shared<helix::ui::FilamentOpHeater>(h.state)};
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A panel Purge replaces another surface's pending load",
                 "[material_preheat][preheat][filament][heater]") {
    ColdNozzle cold;
    auto& h = cold.h;
    auto& heater = cold.heater;

    // The home tile's load is waiting on the nozzle.
    helix::ui::execute_filament_load(nullptr, -1, "[FilamentSensorWidget]");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater.get().pending());

    PanelAccess::handle_purge_button(*h.panel);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater.get().pending()); // replaced, not withdrawn
    h.client.clear_gcode_script_history();

    // Hot enough for whatever material the panel's preset names.
    cold.heat_to(290.0);
    REQUIRE_FALSE(heater.get().pending());
    // The mock records each line of a script on its own: the purge fallback's
    // extrude is G1 E50, the load fallback's first move G1 E56.
    const auto& sent = h.client.gcode_script_history();
    const auto has = [&sent](const std::string& line) {
        return std::find(sent.begin(), sent.end(), line) != sent.end();
    };
    CHECK(has("G1 E50 F600"));
    CHECK_FALSE(has("G1 E56 F1200"));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A panel load that waited raises no prompt once the user has left the panel",
                 "[material_preheat][preheat][filament][heater]") {
    ColdNozzle cold({"extruder", "gcode_macro LOAD_FILAMENT"});
    auto& h = cold.h;
    auto& heater = cold.heater;
    discover_macros(h, {"extruder", "heater_bed", "gcode_macro LOAD_FILAMENT"});
    nlohmann::json config;
    // LENGTH is a parameter nothing prefills, so a prompting dispatch would ask.
    config["gcode_macro LOAD_FILAMENT"]["gcode"] =
        "{% set t = params.TEMP|default(220)|int %}\n{% set l = params.LENGTH|default(50)|int "
        "%}\nM109 S{t}\nG1 E{l} F300";
    helix::MacroParamCache::instance().populate_from_configfile(config, {"LOAD_FILAMENT"});
    int prompts = 0;
    helix::ui::set_filament_param_prompter([&prompts](const std::string&,
                                                      const helix::CachedMacroInfo&,
                                                      const std::map<std::string, std::string>&,
                                                      helix::MacroExecuteCallback) { ++prompts; });
    // The tap happened on the panel; the user is elsewhere when the nozzle is hot.
    REQUIRE(NavigationManager::instance().get_active() != helix::PanelId::Filament);

    PanelAccess::execute_load(*h.panel);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(heater.get().pending());

    cold.heat_to(290.0);
    CHECK_FALSE(heater.get().pending());
    CHECK(prompts == 0);
    helix::ui::set_filament_param_prompter({});
    helix::MacroParamCache::instance().clear();
}

namespace {

/// A shared-heater backend with no tool on the head: it refuses nozzle heat.
std::unique_ptr<helix::AmsBackend> empty_head_indx() {
    auto indx = std::make_unique<helix::test::GcodeCaptureBackend<helix::AmsBackendIndx>>();
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array(
        {"indx", "save_variables", "extruder", "gcode_macro TOOL_POSITIONS",
         "gcode_macro _TOOLCHANGE_VARS", "gcode_macro CHANGE_TOOL", "gcode_macro PARK_TOOL"}));
    indx->set_discovery(hw);
    indx->feed(nlohmann::json{{"save_variables", {{"variables", {{"active_tool", -1}}}}}});
    return indx;
}

int shown_nozzle_target(Harness& h) {
    int current = -1;
    int target = -1;
    h.panel->get_temp(&current, &target);
    return target;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A preset whose nozzle half is refused shows the printer's own target",
                 "[material_preheat][preheat][indx][heat]") {
    MaterialSettingsScope settings;
    Harness h(empty_head_indx());
    discover_macros(h);
    helix_test::ScopedSharedResource<helix::TemperatureController> controller(
        std::make_shared<helix::TemperatureController>(h.state, &h.api));
    REQUIRE_FALSE(helix::AmsState::instance().nozzle_heat_blocked_reason().empty());

    PanelAccess::handle_preset_button(*h.panel, 0);
    helix::ui::UpdateQueue::instance().drain();

    // The bed half still applies; the nozzle half never reached the printer.
    CHECK(h.client.gcode_script_history() ==
          Scripts{"SET_HEATER_TEMPERATURE HEATER=heater_bed TARGET=60"});
    CHECK(shown_nozzle_target(h) == 0);
    helix::AmsState::instance().clear_backends();
}
