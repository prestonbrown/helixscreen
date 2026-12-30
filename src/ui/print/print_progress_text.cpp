// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_progress_text.h"

#include "display_format.h"
#include "display_settings_manager.h"
#include "format_utils.h"
#include "print_cost_service.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "tune_controller.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstdio>
#include <cstring>

namespace helix::ui {

std::string finish_text(const helix::format::FinishClock& clock) {
    if (clock.time.empty())
        return {};
    // The day count stays outside the sentence: "+1" reads the same in every locale.
    std::string text = fmt::format(lv_tr("Done {}"), clock.time);
    if (clock.days_later > 0)
        text += fmt::format(" +{}", clock.days_later);
    return text;
}

void PrintProgressText::init_subjects(SubjectManager& subjects) {
    UI_MANAGED_SUBJECT_STRING(layer_text_subject_, layer_text_buf_, "0 / 0", "print_layer_text",
                              subjects);
    UI_MANAGED_SUBJECT_STRING(filament_used_text_subject_, filament_used_text_buf_, "",
                              "print_filament_used_text", subjects);
    UI_MANAGED_SUBJECT_STRING(elapsed_subject_, elapsed_buf_, "0h 00m", "print_elapsed", subjects);
    UI_MANAGED_SUBJECT_STRING(remaining_subject_, remaining_buf_, "0h 00m", "print_remaining",
                              subjects);
    UI_MANAGED_SUBJECT_STRING(eta_subject_, eta_buf_, "", "print_eta", subjects);
    UI_MANAGED_SUBJECT_STRING(finish_subject_, finish_buf_, "", "print_finish_text", subjects);
    helix::print_cost::ActivePrintCost::instance().init_subjects();
}

void PrintProgressText::refresh_layer() {
    auto& print = printer_state_.print_state();
    const int layer = lifecycle_.current_layer();
    std::string text = display_format::format_layer_progress_compact(
        layer, lifecycle_.total_layers(), print.layer_is_accurate(),
        print.layer_line_z_centimm(
            layer,
            lv_subject_get_int(printer_state_.motion_state().get_gcode_position_z_subject())));
    lv_subject_set_string(&layer_text_subject_, text.c_str());
}

void PrintProgressText::clear_layer() {
    lv_subject_set_string(&layer_text_subject_, " ");
}

void PrintProgressText::refresh_filament_used() {
    int filament_mm =
        lv_subject_get_int(printer_state_.print_state().get_print_filament_used_subject());
    if (filament_mm > 0) {
        std::string fil_str =
            helix::format::format_filament_length(static_cast<double>(filament_mm));
        lv_subject_set_string(&filament_used_text_subject_, fil_str.c_str());
    } else {
        lv_subject_set_string(&filament_used_text_subject_, "");
    }

    // The cost so far moves with the filament the printer reports using.
    const int progress_pct =
        lv_subject_get_int(printer_state_.print_state().get_print_progress_display_subject());
    helix::print_cost::ActivePrintCost::instance().update(
        static_cast<double>(filament_mm), progress_pct / 100.0,
        static_cast<double>(lifecycle_.elapsed_seconds()));
}

void PrintProgressText::refresh_speed_flow() {
    auto& motion = printer_state_.motion_state();
    const double flow = helix::tune::volumetric_flow_mm3_s(
        lv_subject_get_int(motion.get_live_extruder_velocity_subject()),
        printer_state_.get_discovery().filament_diameter_mm());
    std::snprintf(
        speed_buf_, sizeof(speed_buf_), "%s",
        helix::tune::live_rates_text(lv_subject_get_int(motion.get_live_velocity_subject()), flow,
                                     lv_subject_get_int(motion.get_max_accel_subject()))
            .c_str());
}

void PrintProgressText::show_elapsed(int seconds) {
    std::string formatted = helix::format::duration_padded(seconds);
    lv_subject_set_string(&elapsed_subject_, formatted.c_str());
    // The elapsed clock ticks through a pause, when the time left stands still
    // and the finish time slides later.
    refresh_finish();
}

void PrintProgressText::show_remaining(int seconds) {
    std::string formatted = helix::format::duration_padded(seconds);
    lv_subject_set_string(&remaining_subject_, formatted.c_str());
    remaining_seconds_ = seconds;
    refresh_finish();
}

void PrintProgressText::show_time_left(int seconds) {
    show_remaining(seconds);

    bool use_24h = DisplaySettingsManager::instance().get_time_format() == TimeFormat::HOUR_24;
    auto eta_str = helix::format::eta_clock_time(seconds, 0, use_24h);
    lv_subject_set_string(&eta_subject_, eta_str.c_str());
    spdlog::trace("[PrintProgressText] Time remaining updated: {}s, ETA: {}", seconds,
                  lv_subject_get_string(&eta_subject_));
}

void PrintProgressText::refresh_finish(std::time_t now) {
    const bool use_24h =
        DisplaySettingsManager::instance().get_time_format() == TimeFormat::HOUR_24;
    const std::string text =
        finish_text(helix::format::finish_clock(remaining_seconds_, now, use_24h));
    if (text != lv_subject_get_string(&finish_subject_)) {
        lv_subject_set_string(&finish_subject_, text.c_str());
    }
}

} // namespace helix::ui
