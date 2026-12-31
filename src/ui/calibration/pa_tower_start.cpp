// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_tower_start.h"

#include "ui_modal.h"
#include "ui_settings_safety.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bed_drying_controller.h"
#include "bed_plate_context.h"
#include "core/text_io.h"
#include "flow_ratio.h"
#include "macro_param_cache.h"
#include "print_area.h"
#include "print_start_analyzer.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "safety_settings_manager.h"
#include "src/ui/panel_widgets/filament_ops_widget.h"
#include "system/usage_actions.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {

helix::tuning::TestPrintEntry printer_entry() {
    return PrinterDetector::get_test_print(get_printer_state().profile_state().printer_type());
}

} // namespace

bool tower_head_empty(int tool) {
    if (tool >= 0) {
        // A tool changer's heads each carry their own answer; the one global sensor
        // cannot say which head it watches.
        const AmsBackend* backend = AmsState::instance().get_backend();
        const auto has = backend ? backend->head_has_filament(tool) : std::nullopt;
        return has.has_value() && !*has;
    }
    const auto loaded = current_toolhead_loaded();
    return loaded.has_value() && !*loaded;
}

bool refuse_empty_toolhead(int tool, LifetimeToken owner) {
    if (!tower_head_empty(tool)) {
        return false;
    }
    spdlog::info("[PaTower] Refusing a test tower: no filament in the toolhead (tool {})", tool);
    ConfirmOptions options;
    options.owner_token = std::move(owner);
    modal_confirm(
        lv_tr("No filament loaded"),
        lv_tr("The test tower needs filament in the toolhead. Load it from the Filament panel, "
              "then start again."),
        ModalSeverity::Warning, lv_tr("Open Filament"), []() { helix::open_filament_controls(); },
        options);
    return true;
}

void confirm_test_print(const std::string& title, const std::string& bed_message,
                        const helix::tuning::MachineMacros& macros, LifetimeToken owner,
                        std::function<void()> start, std::function<void()> on_declined) {
    helix::settings::apply_test_print_confirm_default();
    if (!SafetySettingsManager::instance().get_test_print_require_confirmation()) {
        ensure_bed_clear_then(std::move(owner), std::move(start), std::move(on_declined));
        return;
    }
    // The calibrations' one confirmation: it marks the bed cleared, so nothing asks again.
    confirm_calibration_start(title, test_print_source(macros) + " " + bed_message, lv_tr("Start"),
                              std::move(owner), std::move(start), std::move(on_declined));
}

void confirm_tower_print(const std::string& bed_message, const helix::tuning::MachineMacros& macros,
                         LifetimeToken owner, std::function<void()> start) {
    confirm_test_print(lv_tr("Print the test tower?"), bed_message, macros, std::move(owner),
                       [start = std::move(start)]() {
                           helix::usage::count(helix::usage::Action::PaTowerStarted);
                           start();
                       });
}

std::string test_print_source(const helix::tuning::MachineMacros& macros) {
    if (!macros.commands.start.empty()) {
        return lv_tr("Uses the start commands this printer's maker set.");
    }
    if (macros.start.empty()) {
        return lv_tr("Your printer has no start macro, so HelixScreen homes and heats it.");
    }
    if (macros.end.empty()) {
        return fmt::format(fmt::runtime(lv_tr("Uses your printer's {} macro.")), macros.start);
    }
    return fmt::format(fmt::runtime(lv_tr("Uses your printer's {} and {} macros.")), macros.start,
                       macros.end);
}

std::string test_print_start_refusal(const helix::tuning::MachineMacros& macros) {
    if (macros.unfilled_param.empty()) {
        return {};
    }
    const std::string text =
        fmt::format(fmt::runtime(lv_tr("{} needs a value for {} that a test print does not "
                                       "have. Give it a default in the macro.")),
                    macros.unfilled_macro, macros.unfilled_param);
    // The screens show it from 256-byte buffers, and the macro's own names have any length.
    return std::string(text_io::utf8_prefix(text, 255));
}

void select_test_print_head(helix::tuning::MachineSetup& machine, int tool) {
    machine.tool = tool;
    // On a rig whose T<n> loads a lane, the backend knows the head-only command.
    const AmsBackend* backend = AmsState::instance().get_backend();
    // HEAD_LABEL_OK: with no AMS backend a tool is a head
    machine.select_head_gcode = backend ? backend->head_select_gcode(tool)
                                        : "T" + std::to_string(tool); // DISPLAY_NUMBERING_OK: gcode
}

std::string test_print_head_refusal(const helix::tuning::MachineSetup& machine) {
    if (!ToolState::instance().head_number_for_nozzle(machine.heater)) {
        spdlog::warn("[PaTower] Refusing a test print: no tool holds nozzle '{}'", machine.heater);
        return lv_tr("No nozzle is mounted. Pick up a tool, then try again.");
    }
    if (machine.tool < 0 || !machine.select_head_gcode.empty()) {
        return {};
    }
    return lv_tr("The printer did not say how to pick up this toolhead yet. Try again once "
                 "its filament system has finished connecting.");
}

void add_test_print_commands(helix::tuning::MachineSetup& machine, const std::string& catalog_id) {
    machine.flow_ratio = helix::flow_ratio::ratio_for(machine.material, catalog_id);
    const auto& cache = MacroParamCache::instance();
    const std::vector<std::string> starts(std::begin(PrintStartAnalyzer::kMacroNames),
                                          std::end(PrintStartAnalyzer::kMacroNames));
    const std::vector<std::string> ends(std::begin(PrintStartAnalyzer::kEndMacroNames),
                                        std::end(PrintStartAnalyzer::kEndMacroNames));
    machine.macros = helix::tuning::choose_print_commands(
        printer_entry().commands, starts, ends,
        [&cache](const std::string& name) -> std::optional<std::vector<helix::MacroParam>> {
            if (!cache.has_macro(name)) {
                return std::nullopt;
            }
            return cache.call_params(name);
        });
    machine.macros.home_before_start =
        !machine.macros.start.empty() && cache.macro_homes(machine.macros.start) == false;
    machine.start_purges =
        machine.macros.commands.start.empty() && cache.macro_purges(machine.macros.start);
    machine.covers = test_print_area().value_or(helix::tuning::PrintArea{});
    const AmsBackend* backend = AmsState::instance().get_backend();
    machine.start_tool = machine.tool >= 0 ? machine.tool
                         : backend         ? backend->get_current_tool()
                                           : -1;
}

std::optional<helix::tuning::PrintArea> test_print_area() {
    return helix::tuning::print_area_of(get_printer_state());
}

} // namespace helix::ui
