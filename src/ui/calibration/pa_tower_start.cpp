// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_tower_start.h"

#include "ui_modal.h"
#include "ui_settings_safety.h"
#include "ui_temperature_utils.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bed_drying_controller.h"
#include "bed_plate_context.h"
#include "core/text_io.h"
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

void confirm_test_print(const std::string& title, const std::string& message,
                        const helix::tuning::MachineSetup& machine, LifetimeToken owner,
                        std::function<void()> start) {
    helix::settings::apply_test_print_confirm_default();
    if (!SafetySettingsManager::instance().get_test_print_require_confirmation()) {
        ensure_bed_clear_then(std::move(owner), std::move(start));
        return;
    }
    // The calibrations' one confirmation: it marks the bed cleared, so nothing asks again.
    confirm_calibration_start(title, message + "\n\n" + test_print_summary(machine), lv_tr("Start"),
                              std::move(owner), std::move(start));
}

void confirm_tower_print(const std::string& message, const helix::tuning::MachineSetup& machine,
                         LifetimeToken owner, std::function<void()> start) {
    confirm_test_print(lv_tr("Print the test tower?"), message, machine, std::move(owner),
                       [start = std::move(start)]() {
                           helix::usage::count(helix::usage::Action::PaTowerStarted);
                           start();
                       });
}

std::string test_print_start_text(const helix::tuning::MachineMacros& macros) {
    if (!macros.commands.start.empty()) {
        return lv_tr("Starts with this printer's own commands.");
    }
    if (macros.start.empty()) {
        return macros.end.empty()
                   ? std::string(lv_tr("Homes and heats by itself."))
                   : fmt::format(fmt::runtime(lv_tr("Homes and heats by itself, ends with {}.")),
                                 macros.end);
    }
    if (macros.end.empty()) {
        return fmt::format(fmt::runtime(lv_tr("Starts with {}.")), macros.start);
    }
    return fmt::format(fmt::runtime(lv_tr("Starts with {}, ends with {}.")), macros.start,
                       macros.end);
}

std::string test_print_summary(const helix::tuning::MachineSetup& machine) {
    const std::string nozzle = units::format_display_temp(machine.nozzle_temp);
    std::string heat = machine.heated_bed
                           ? fmt::format(fmt::runtime(lv_tr("Nozzle {}, bed {}")), nozzle,
                                         units::format_display_temp(machine.bed_temp))
                           : fmt::format(fmt::runtime(lv_tr("Nozzle {}")), nozzle);
    if (!machine.material.empty()) {
        heat += " · " + machine.material;
    }
    return test_print_start_text(machine.macros) + "\n" + heat;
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

void add_test_print_commands(helix::tuning::MachineSetup& machine) {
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
            return cache.get(name).params;
        });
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
