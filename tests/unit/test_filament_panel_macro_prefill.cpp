// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_panel_macro_prefill.cpp
 * @brief The Filament panel hands its Load / Unload / Purge macros the nozzle temperature it
 *        knows, and the parameter modal sends a prefill as a value, not a hint.
 */

#include "ui_ams_sidebar.h"
#include "ui_panel_filament.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_panel_macro_harness.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/lane_material_backend.h"
#include "../test_helpers/load_filament_expression_default.h"
#include "../test_helpers/zmod_c5_wiring.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "filament_database.h"
#include "filament_op_router.h"
#include "filament_op_slot_resolver.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "macro_executor.h"
#include "macro_param_cache.h"
#include "macro_param_overlay.h"
#include "moonraker_api.h"
#include "post_op_cooldown_manager.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "standard_macros.h"
#include "tool_state.h"

#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using TA = helix::ui::FilamentPanelTestAccess;
using ParamValues = std::map<std::string, std::string>;
using Scripts = std::vector<std::string>;
using PrefillPanelHarness = helix::test::FilamentPanelMacroHarness;

namespace {

/// No purge macro on the printer: Purge takes the built-in fallback.
void init_without_purge_macro() {
    helix::PrinterDiscovery hardware;
    hardware.parse_objects(nlohmann::json{"extruder"});
    StandardMacros::instance().reset();
    StandardMacros::instance().init(hardware);
    REQUIRE(StandardMacros::instance().get(StandardMacroSlot::Purge).is_empty());
}

/// A macro that takes a nozzle temperature and one parameter the panel cannot know.
constexpr const char* kLoadWithLength = "{% set t = params.EXTRUDER_TEMP|default(220)|int %}\n"
                                        "{% set l = params.LENGTH|default(100)|float %}\n"
                                        "M109 S{t}\nG1 E{l} F300";

/// A load macro that also reads the temperature it purges at.
constexpr const char* kLoadWithPurgeTemp = "{% set t = params.EXTRUDER_TEMP|default(220)|int %}\n"
                                           "{% set p = params.PURGE_TEMP|default(250)|int %}\n"
                                           "M109 S{t}\nG1 E50 F300\nM109 S{p}\nG1 E30 F300";

/// Three parameters, the nozzle temperature in the middle.
constexpr const char* kTempBetweenTwo = "{% set l = params.LENGTH|default(100)|float %}\n"
                                        "{% set t = params.EXTRUDER_TEMP|default(220)|int %}\n"
                                        "{% set s = params.SPEED|default(5)|float %}\n"
                                        "M109 S{t}\nG1 E{l} F{s * 60}";

/// A purge that changes to tool T first, the first tool unless told.
constexpr const char* kPurgeOnTool = "{% set t = params.T|default(0)|int %}\n"
                                     "T{t}\nG1 E25 F450";

/// T is a temperature.
constexpr const char* kPurgeTIsTemp = "{% set c = params.T|default(45)|int %}\nM109 S{c}\nG1 E25";

constexpr const char* kPurgeTempOnly =
    "{% set t = params.PURGE_TEMP|default(240)|int %}\nM109 S{t}\nG1 E30 F300";

} // namespace

// The hotter of the live target and the material, never at or below the printer's extrusion
// minimum (a whole degree above a fractional one) nor above its maximum. A macro the known values
// cover runs with no dialog; otherwise the dialog opens with them typed in.
TEST_CASE_METHOD(LVGLUITestFixture, "Load, Unload and Purge hand their macro the temperature known",
                 "[filament][prefill]") {
    constexpr const char* kLoad = helix::test::kLoadFilamentExpressionDefault;
    constexpr const char* kUnload =
        "{% set t = params.TEMP|default(200)|int %}\nM109 S{t}\nG1 E-60 F600";
    constexpr const char* kPurgeWithLength = "{% set t = params.PURGE_TEMP|default(240)|int %}\n"
                                             "{% set l = params.LENGTH|default(30)|float %}\n"
                                             "M109 S{t}\nG1 E{l} F300";
    constexpr const char* kPurgePlainTemp =
        "{% set t = params.TEMP|default(240)|int %}\nM109 S{t}\nG1 E30 F300";
    constexpr int kNotChosen = -2; ///< the panel's own material selection is left alone
    constexpr int kNoPreset = -1;

    const auto preset = filament::find_material(helix::presets::name(0));
    REQUIRE(preset);
    const int preset_temp = helix::ui::load_preheat_temp(*preset);
    REQUIRE(preset_temp > 0);

    enum class Op { Load, Unload, Purge };
    struct Row {
        const char* name;
        Op op;
        const char* macro;
        double target;
        double min_c, max_c; ///< 0: the printer's limits are left alone
        int preset;
        int spool_c; ///< external spool temperature, 0 for none
        int lane_c;  ///< an AMS lane's material temperature, 0 for no backend
        int lane, selected_slot;
        ParamValues prefill;  ///< what the dialog opens with
        std::string sent;     ///< empty: the dialog opens instead
        bool zmod_t3 = false; ///< a Creator 5 Pro on Z-Mod holding T3
    };
    const std::string load = "LOAD_FILAMENT EXTRUDER_TEMP=";
    const Row row = GENERATE_COPY(values<Row>({
        {"live target", Op::Load, kLoad, 260, 0, 0, kNotChosen, 0, 0, 0, -1, {}, load + "260"},
        {"heater off, preset",
         Op::Load,
         kLoad,
         0,
         0,
         0,
         0,
         0,
         0,
         0,
         -1,
         {},
         load + std::to_string(preset_temp)},
        {"nothing known", Op::Load, kLoad, 0, 0, 0, kNoPreset, 0, 0, 0, -1, {}, ""},
        {"a parameter nothing fills",
         Op::Load,
         kLoadWithLength,
         260,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {{"EXTRUDER_TEMP", "260"}},
         ""},
        {"PURGE_TEMP is left to the dialog",
         Op::Load,
         kLoadWithPurgeTemp,
         260,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {{"EXTRUDER_TEMP", "260"}},
         ""},
        {"unload, live target",
         Op::Unload,
         kUnload,
         250,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {},
         "UNLOAD_FILAMENT TEMP=250"},
        {"purge, live target",
         Op::Purge,
         kPurgeTempOnly,
         255,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {},
         "PURGE PURGE_TEMP=255"},
        {"purge asks",
         Op::Purge,
         kPurgeWithLength,
         255,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {{"PURGE_TEMP", "255"}},
         ""},
        {"purge offers only PURGE_TEMP",
         Op::Purge,
         kPurgePlainTemp,
         255,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {},
         ""},
        // A paused printer holds its nozzle at a standby below the minimum.
        {"standby below the minimum", Op::Load, kLoad, 140, 180, 0, kNoPreset, 0, 0, 0, -1, {}, ""},
        {"below the minimum, spool",
         Op::Load,
         kLoad,
         140,
         180,
         0,
         kNoPreset,
         240,
         0,
         0,
         -1,
         {},
         load + "240"},
        {"material over the hotend's max",
         Op::Load,
         kLoad,
         0,
         180,
         280,
         kNoPreset,
         290,
         0,
         0,
         -1,
         {},
         ""},
        {"fractional minimum", Op::Load, kLoad, 181, 180.5, 0, kNoPreset, 0, 0, 0, -1, {}, ""},
        {"live hotter than material",
         Op::Load,
         kLoad,
         260,
         0,
         0,
         kNoPreset,
         240,
         0,
         0,
         -1,
         {},
         load + "260"},
        {"material hotter than live",
         Op::Load,
         kLoad,
         200,
         0,
         0,
         kNoPreset,
         240,
         0,
         0,
         -1,
         {},
         load + "240"},
        {"AMS lane material", Op::Load, kLoad, 0, 0, 0, kNoPreset, 0, 235, 2, -1, {}, load + "235"},
        {"purge, heater off, spool",
         Op::Purge,
         kPurgeTempOnly,
         0,
         0,
         0,
         kNoPreset,
         245,
         0,
         0,
         -1,
         {},
         "PURGE PURGE_TEMP=245"},
        // Lane 1 is loaded and names the material; the selected tool's slot 3 names none.
        {"purge, the loaded lane",
         Op::Purge,
         kPurgeTempOnly,
         0,
         0,
         0,
         kNoPreset,
         0,
         235,
         1,
         3,
         {},
         "PURGE PURGE_TEMP=235"},
        {"purge names the active tool",
         Op::Purge,
         kPurgeOnTool,
         255,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {},
         "PURGE T=3",
         true},
        {"T that is a temperature",
         Op::Purge,
         kPurgeTIsTemp,
         255,
         0,
         0,
         kNotChosen,
         0,
         0,
         0,
         -1,
         {},
         "",
         true},
    }));
    CAPTURE(row.name);
    const char* macro_name = row.op == Op::Load     ? "LOAD_FILAMENT"
                             : row.op == Op::Unload ? "UNLOAD_FILAMENT"
                                                    : "PURGE";
    std::unique_ptr<AmsBackend> backend;
    if (row.lane_c)
        backend = std::make_unique<helix::test::LaneMaterialBackend>(row.lane, row.lane_c,
                                                                     row.selected_slot);
    PrefillPanelHarness h(std::move(backend));
    h.cache_macros({{macro_name, row.macro}});
    if (row.zmod_t3) {
        // The tool changer as Z-Mod publishes it: no tool carries a number of its own.
        auto zmod = std::make_unique<helix::test::ToolChangerHelper>(4);
        helix::test::wire_zmod(*zmod);
        zmod->feed({{"zmod_color", {{"active_tool_id", 3}}}});
        ToolState::instance().init_tools(helix::test::zmod_c5_discovery());
        AmsState::instance().set_backend(std::move(zmod));
        AmsState::instance().sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ToolState::instance().active_tool_index() == 3);
    }
    if (row.max_c > 0)
        h.set_safety_limits(row.min_c, row.max_c);
    else if (row.min_c > 0)
        h.set_safety_limits(row.min_c);
    h.set_extruder_target(row.target);
    if (row.preset != kNotChosen)
        TA::set_selected_material(*h.panel, row.preset);
    if (row.spool_c)
        h.set_external_spool(row.spool_c);

    if (row.op == Op::Load)
        TA::execute_load(*h.panel);
    else if (row.op == Op::Unload)
        TA::execute_unload(*h.panel);
    else
        TA::execute_purge(*h.panel);

    CHECK(h.prompt_count == (row.sent.empty() ? 1 : 0));
    if (row.sent.empty()) {
        CHECK(h.prompted_macro == macro_name);
        CHECK(h.prompted_prefill == row.prefill);
        CHECK(h.sent_for(macro_name).empty());
    } else {
        CHECK(h.sent_for(macro_name) == Scripts{row.sent});
    }
}

namespace {

class ParamPanelFixture : public LVGLUITestFixture {
  public:
    ParamPanelFixture() {
        // Synchronous close, so a dismissed panel is gone by the next drain.
        prev_animations_ = helix::DisplaySettingsManager::instance().get_animations_enabled();
        helix::DisplaySettingsManager::instance().set_animations_enabled(false);
    }

    ~ParamPanelFixture() override {
        modal.close();
        process_lvgl(20);
        helix::DisplaySettingsManager::instance().set_animations_enabled(prev_animations_);
    }

    void press_run() {
        lv_obj_t* run = lv_obj_find_by_name(modal.get_root(), "btn_run");
        REQUIRE(run != nullptr);
        lv_obj_send_event(run, LV_EVENT_CLICKED, nullptr);
    }

    /// Show the panel for @p params with @p prefill typed in.
    void show(const std::vector<helix::MacroParam>& params, const ParamValues& prefill) {
        modal.show_for_macro(
            lv_screen_active(), "LOAD_FILAMENT", params,
            [this](const helix::MacroParamResult& result) {
                ++runs;
                sent = result;
            },
            prefill);
        REQUIRE(modal.get_root() != nullptr);
        UITest::advance_ms(50); // the push settles and the panel answers taps
    }

    /// Every field's text, in the order the fields are laid out.
    std::vector<std::string> field_texts() const {
        std::vector<std::string> texts;
        lv_obj_t* list = lv_obj_find_by_name(modal.get_root(), "param_list");
        REQUIRE(list != nullptr);
        const uint32_t count = lv_obj_get_child_count(list);
        for (uint32_t i = 0; i < count; ++i) {
            lv_obj_t* input =
                lv_obj_find_by_name(lv_obj_get_child(list, static_cast<int32_t>(i)), "field_input");
            REQUIRE(input != nullptr);
            texts.emplace_back(lv_textarea_get_text(input));
        }
        return texts;
    }

    helix::MacroParamOverlay modal;
    int runs = 0;
    helix::MacroParamResult sent;

  private:
    bool prev_animations_ = true;
};

} // namespace

TEST_CASE_METHOD(ParamPanelFixture, "A prefill is typed into its parameter's field and sent on Run",
                 "[filament][prefill][macro_params]") {
    struct Row {
        const char* macro;
        bool cleared; ///< the user empties the field, leaving the parameter to the macro
        std::vector<std::string> fields;
    };
    const Row row = GENERATE(values<Row>({
        {helix::test::kLoadFilamentExpressionDefault, false, {"260"}},
        {helix::test::kLoadFilamentExpressionDefault, true, {""}},
        {kTempBetweenTwo, false, {"", "260", ""}},
    }));
    CAPTURE(row.fields.size(), row.cleared);
    const auto params = helix::parse_macro_params(row.macro);
    REQUIRE(params.size() == row.fields.size());
    show(params, {{"EXTRUDER_TEMP", "260"}});
    if (row.cleared) {
        lv_obj_t* field = lv_obj_find_by_name(modal.get_root(), "field_input");
        REQUIRE(field != nullptr);
        // Where the value comes from, not template source.
        CHECK(std::string(lv_textarea_get_placeholder_text(field)) == lv_tr("Printer default"));
        lv_textarea_set_text(field, "");
    }
    CHECK(field_texts() == row.fields);

    press_run();
    process_lvgl(20);

    CHECK(runs == 1);
    CHECK(sent.params == (row.cleared ? ParamValues{} : ParamValues{{"EXTRUDER_TEMP", "260"}}));

    // A tool nobody knows has to be typed: empty or not a number does not run.
    auto tool = helix::parse_macro_params("T{params.T|default(0)|int}");
    helix::require_tool_number(tool);
    show(tool, {});
    lv_obj_t* tool_field = lv_obj_find_by_name(modal.get_root(), "field_input");
    REQUIRE(tool_field != nullptr);
    for (const char* text : {"", "x", "1"}) {
        lv_textarea_set_text(tool_field, text);
        press_run();
        process_lvgl(20);
        CHECK(runs == (std::string(text) == "1" ? 2 : 1));
    }
    process_lvgl(20);
    CHECK(sent.params == ParamValues{{"T", "1"}});
}

// A purge preamble (home, then travel to the purge bin) runs under the homing budget, which is
// longer than the panel's operation timeout: the guard outlasts it.

using helix::test::FilamentPanelMacroHarness;

namespace {

struct BinBackend : helix::AmsBackendMock {
    BinBackend() : helix::AmsBackendMock(2) {}
    std::string purge_preamble_gcode(bool) const override {
        return "TEST_BIN_PREAMBLE";
    }
};

/// Runs LVGL's clock forward by @p ms in one step, firing whatever came due.
void advance_clock(uint32_t ms) {
    lv_tick_inc(ms);
    lv_timer_handler();
    helix::ui::UpdateQueue::instance().drain();
}

bool sent_any(const FilamentPanelMacroHarness& h, const std::string& needle) {
    for (const auto& script : h.client.gcode_script_history()) {
        if (script.find(needle) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// Waits out the panel's own operation budget while the preamble is unanswered.
void outlast_operation_budget() {
    advance_clock(FilamentPanel::kOperationTimeoutMs + 1000);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A purge's guard outlasts a slow bin preamble",
                 "[filament][purge_preamble][op_timeout_expire]") {
    const bool macro = GENERATE(true, false);
    CAPTURE(macro);
    FilamentPanelMacroHarness h(std::make_unique<BinBackend>());
    if (macro)
        h.cache_macros({{"PURGE", kPurgeTempOnly}});
    else
        init_without_purge_macro();
    h.set_extruder_target(255.0);

    h.client.defer_next("printer.gcode.script");
    TA::execute_purge(*h.panel);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(h.client.last_send_script().find("TEST_BIN_PREAMBLE") != std::string::npos);
    REQUIRE(TA::operation_active(*h.panel));

    outlast_operation_budget();
    CHECK(TA::operation_active(*h.panel));

    // The purge that follows still answers to the panel's own budget.
    h.client.defer_next("printer.gcode.script");
    h.client.fire_deferred("printer.gcode.script");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(h.client.last_send_script().find(macro ? "PURGE PURGE_TEMP=255" : "G1 E") !=
            std::string::npos);
    REQUIRE(TA::operation_active(*h.panel));
    outlast_operation_budget();
    CHECK_FALSE(TA::operation_active(*h.panel));
}

TEST_CASE_METHOD(LVGLUITestFixture, "A purge that failed during its bin preamble does not run late",
                 "[filament][purge_preamble][unknown_command]") {
    const bool macro = GENERATE(true, false);
    CAPTURE(macro);
    FilamentPanelMacroHarness h(std::make_unique<BinBackend>());
    if (macro)
        h.cache_macros({{"PURGE", kPurgeTempOnly}});
    else
        init_without_purge_macro();
    h.set_extruder_target(255.0);

    h.client.defer_next("printer.gcode.script");
    TA::execute_purge(*h.panel);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(h.client.last_send_script().find("TEST_BIN_PREAMBLE") != std::string::npos);

    h.panel->fail_op_on_unknown_command("STATUS_PURGING");
    REQUIRE_FALSE(TA::operation_active(*h.panel));

    h.client.fire_deferred("printer.gcode.script");
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(sent_any(h, macro ? "PURGE PURGE_TEMP" : "G1 E"));
    CHECK_FALSE(TA::operation_active(*h.panel));
}

namespace {

constexpr const char* kChutePurge = "TEST_CHUTE_PURGE";

struct ChuteBackend : helix::AmsBackendMock {
    ChuteBackend() : helix::AmsBackendMock(2) {}
    std::string manual_purge_gcode(int length_mm, int feedrate_mm_min) const override {
        return std::string(kChutePurge) + " E" + std::to_string(length_mm) + " F" +
               std::to_string(feedrate_mm_min);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Purge takes the macro, else the chute, else extrudes in place",
                 "[filament][purge_chute]") {
    struct Row {
        bool chute, macro;
        const char* sent;  ///< how the last script starts
        const char* never; ///< appears in no script
    };
    const Row row = GENERATE(values<Row>({
        // The feed rate follows the loaded material's flow limit; [purge_flow] covers it.
        {true, false, "TEST_CHUTE_PURGE E50 F", "M83"},
        {false, false, "M83\nG1 E50 F", "TEST_CHUTE_PURGE"},
        {true, true, "PURGE PURGE_TEMP=255", "TEST_CHUTE_PURGE"},
    }));
    CAPTURE(row.chute, row.macro);
    std::unique_ptr<AmsBackend> backend;
    if (row.chute)
        backend = std::make_unique<ChuteBackend>();
    else
        backend = std::make_unique<helix::AmsBackendMock>(2);
    PrefillPanelHarness h(std::move(backend));
    if (row.macro)
        h.cache_macros({{"PURGE", kPurgeTempOnly}});
    else
        init_without_purge_macro();
    h.set_extruder_target(255.0);

    TA::execute_purge(*h.panel);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(h.client.last_send_script().rfind(row.sent, 0) == 0);
    CHECK_FALSE(sent_any(h, row.never));
}
