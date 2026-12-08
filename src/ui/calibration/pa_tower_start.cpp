// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_tower_start.h"

#include "ui_modal.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bed_drying_controller.h"
#include "bed_plate_context.h"
#include "macro_param_cache.h"
#include "print_start_analyzer.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/filament_ops_widget.h"
#include "system/usage_actions.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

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

void confirm_tower_print(const std::string& message, LifetimeToken owner,
                         std::function<void()> start) {
    // The calibrations' one confirmation: it marks the bed cleared, so nothing asks again.
    confirm_calibration_start(lv_tr("Print the test tower?"), message, lv_tr("Start"),
                              std::move(owner), [start = std::move(start)]() {
                                  helix::usage::count(helix::usage::Action::PaTowerStarted);
                                  start();
                              });
}

helix::tuning::MachineMacros test_print_macros() {
    const auto& cache = MacroParamCache::instance();
    const std::vector<std::string> starts(std::begin(PrintStartAnalyzer::kMacroNames),
                                          std::end(PrintStartAnalyzer::kMacroNames));
    const std::vector<std::string> ends(std::begin(PrintStartAnalyzer::kEndMacroNames),
                                        std::end(PrintStartAnalyzer::kEndMacroNames));
    return helix::tuning::pick_machine_macros(
        starts, ends, [&cache](const std::string& name) -> std::optional<std::vector<std::string>> {
            if (!cache.has_macro(name)) {
                return std::nullopt;
            }
            std::vector<std::string> params;
            for (const auto& param : cache.get(name).params) {
                params.push_back(param.name);
            }
            return params;
        });
}

std::optional<helix::tuning::PrintArea> test_print_area() {
    auto& state = get_printer_state();
    const AxisBounds machine = state.motion_state().get_axis_bounds();
    const AxisBounds gcode = state.motion_state().get_gcode_axis_bounds();
    helix::tuning::AreaSources src;
    src.has_axes = gcode.has_x && gcode.has_y;
    src.axis_x_min = gcode.x_min;
    src.axis_x_max = gcode.x_max;
    src.axis_y_min = gcode.y_min;
    src.axis_y_max = gcode.y_max;
    const auto& discovery = state.get_discovery();
    src.round_bed = circular_bed_kinematics(discovery.kinematics());
    const BuildVolume& volume = discovery.build_volume();
    if (volume.plate_x_max > volume.plate_x_min && volume.plate_y_max > volume.plate_y_min) {
        // The plate is declared in machine space; shift it by the same offset
        // that turns the machine axes into gcode ones.
        const float dx = gcode.x_min - machine.x_min;
        const float dy = gcode.y_min - machine.y_min;
        src.has_plate = true;
        src.plate_x_min = volume.plate_x_min + dx;
        src.plate_x_max = volume.plate_x_max + dx;
        src.plate_y_min = volume.plate_y_min + dy;
        src.plate_y_max = volume.plate_y_max + dy;
    }
    return helix::tuning::printable_area(src);
}

} // namespace helix::ui
