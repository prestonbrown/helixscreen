// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_calibration_pa.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_overlay_pa_tuning.h"
#include "ui_temperature_utils.h"
#include "ui_toast_manager.h"

#include "active_material_provider.h"
#include "ams_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "bed_plate_context.h"
#include "calibration_history_store.h"
#include "calibration_intro_text.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/temperature_units.h"
#include "core/text_io.h"
#include "core/timer_guard.h"
#include "filament_database.h"
#include "filament_op_slot_resolver.h"
#include "i18n_plural.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "pa_calibration.h"
#include "pa_calibration_run.h"
#include "pa_result_store.h"
#include "pa_tuning.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "temperature_controller.h"
#include "theme_manager.h"
#include "thermal_rate_model.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>

namespace helix::ui {

namespace {

using helix::pa::format_k;

/// m:ss, the shape of a clock somebody is actually waiting on.
std::string format_clock(int seconds) {
    if (seconds < 0) {
        seconds = 0;
    }
    return fmt::format("{}:{:02d}", seconds / 60, seconds % 60);
}

/// The nozzle temperature preset @p slot prints at, branded product included.
int slot_nozzle_temp(int slot) {
    const auto temps = helix::presets::slot_temps(slot);
    return temps ? temps->nozzle : PACalibrationPanel::kTempDefault;
}

/// The nozzle temperature the filament database recommends for @p material.
int material_nozzle_temp(const std::string& material) {
    auto mat = filament::find_material(material.c_str());
    return mat ? mat->nozzle_recommended() : PACalibrationPanel::kTempDefault;
}

} // namespace

// CONSTRUCTION

PACalibrationPanel::~PACalibrationPanel() {
    // A raw timer cancelled only in cleanup() stays armed on a freed `this`
    // when StaticPanelRegistry::destroy_all() runs before lv_deinit()
    // (CLAUDE.md threading rule 5). Both paths share cancel_eta_timer().
    cancel_eta_timer();
    cancel_run_timer();
    if (!StaticPanelRegistry::is_destroyed()) {
        deinit_subjects();
    }
}

// SUBJECTS

void PACalibrationPanel::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(state_subject_, IDLE, "pa_cal_state", subjects_);
        UI_MANAGED_SUBJECT_INT(multi_tool_, 0, "pa_cal_multi_tool", subjects_);
        UI_MANAGED_SUBJECT_INT(tool_count_, 1, "pa_cal_tool_count", subjects_);
        UI_MANAGED_SUBJECT_INT(inputs_live_, 1, "pa_cal_inputs_live", subjects_);
        UI_MANAGED_SUBJECT_INT(progress_, 0, "pa_cal_progress", subjects_);
        UI_MANAGED_SUBJECT_INT(result_plausible_, 1, "pa_cal_result_plausible", subjects_);
        UI_MANAGED_SUBJECT_INT(action_is_stop_, 0, "pa_cal_action_is_stop", subjects_);
        UI_MANAGED_SUBJECT_INT(has_filament_, 0, "pa_cal_has_filament", subjects_);
        UI_MANAGED_SUBJECT_COLOR(filament_color_, theme_manager_get_color("elevated_bg"),
                                 "pa_cal_filament_color", subjects_);

        for (int i = 0; i < kMaxTools; ++i) {
            UI_MANAGED_SUBJECT_INT(tool_selected_[i], i == 0 ? 1 : 0,
                                   fmt::format("pa_cal_tool_selected_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(tool_sub_[i], tool_sub_buf_[i], "",
                                      fmt::format("pa_cal_tool_sub_{}", i).c_str(), subjects_);
        }

        for (int i = 0; i < kPresetSlots; ++i) {
            UI_MANAGED_SUBJECT_INT(preset_selected_[i], 0,
                                   fmt::format("pa_cal_preset_selected_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(preset_temp_[i], preset_temp_buf_[i], "",
                                      fmt::format("pa_cal_preset_temp_{}", i).c_str(), subjects_);
        }

        for (int i = 0; i < kPhaseCount; ++i) {
            UI_MANAGED_SUBJECT_INT(phase_state_[i], 0,
                                   fmt::format("pa_cal_phase_state_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(phase_name_[i], phase_name_buf_[i], "",
                                      fmt::format("pa_cal_phase_name_{}", i).c_str(), subjects_);
            UI_MANAGED_SUBJECT_STRING(phase_meta_[i], phase_meta_buf_[i], "",
                                      fmt::format("pa_cal_phase_meta_{}", i).c_str(), subjects_);
        }

        UI_MANAGED_SUBJECT_STRING(temp_display_, temp_display_buf_, "", "pa_cal_temp_display",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(temp_note_, temp_note_buf_, "", "pa_cal_temp_note", subjects_);
        UI_MANAGED_SUBJECT_STRING(phase_label_, phase_label_buf_, "", "pa_cal_phase_label",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(big_, big_buf_, "", "pa_cal_big", subjects_);
        UI_MANAGED_SUBJECT_STRING(big_sub_, big_sub_buf_, "", "pa_cal_big_sub", subjects_);
        UI_MANAGED_SUBJECT_STRING(remaining_, remaining_buf_, "--:--", "pa_cal_remaining",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(prog_foot_, prog_foot_buf_, "", "pa_cal_prog_foot", subjects_);
        UI_MANAGED_SUBJECT_STRING(result_, result_buf_, "--", "pa_cal_result", subjects_);
        UI_MANAGED_SUBJECT_STRING(keep_note_, keep_note_buf_, "", "pa_cal_keep_note", subjects_);
        UI_MANAGED_SUBJECT_STRING(spool_text_, spool_text_buf_, "", "pa_cal_spool_text", subjects_);
        UI_MANAGED_SUBJECT_INT(can_save_spool_, 0, "pa_cal_can_save_spool", subjects_);
        UI_MANAGED_SUBJECT_STRING(result_sanity_, result_sanity_buf_, "", "pa_cal_result_sanity",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(error_title_, error_title_buf_, "", "pa_cal_error_title",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(error_detail_, error_detail_buf_, "", "pa_cal_error_detail",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(error_hint_, error_hint_buf_, "", "pa_cal_error_hint", subjects_);
        UI_MANAGED_SUBJECT_STRING(action_text_, action_text_buf_, "Start", "pa_cal_action_text",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(filament_name_, filament_name_buf_, "", "pa_cal_filament_name",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(filament_sub_, filament_sub_buf_, "", "pa_cal_filament_sub",
                                  subjects_);
        UI_MANAGED_SUBJECT_STRING(intro_heat_, intro_heat_buf_, "", "pa_cal_intro_heat", subjects_);
    });
}

void PACalibrationPanel::register_callbacks() {
    register_xml_callbacks({
        {"on_pa_cal_action",
         [](lv_event_t*) {
             auto& panel = get_global_pa_cal_panel();
             if (panel.state_ == HEATING || panel.state_ == MEASURING) {
                 panel.stop_run(/*user_requested=*/true);
             } else {
                 panel.confirm_and_start();
             }
         }},
        {"on_pa_cal_start", [](lv_event_t*) { get_global_pa_cal_panel().confirm_and_start(); }},
        {"on_pa_cal_save_spool", [](lv_event_t*) { get_global_pa_cal_panel().save_to_spool(); }},
        {"on_pa_cal_tower",
         [](lv_event_t*) {
             // Pressure advance by eye on a printed tower, for printers or
             // filaments the measured run does not suit.
             auto& tuner = get_global_pa_tuning_overlay();
             tuner.set_api(get_global_pa_cal_panel().api_);
             tuner.show(lv_screen_active());
         }},
        {"on_pa_cal_reset",
         [](lv_event_t*) {
             // Back to the setup screen, not straight into another run: after seeing a
             // number the usual next move is to change the tool or the temperature, and
             // re-running the identical measurement is rarely what was meant.
             auto& panel = get_global_pa_cal_panel();
             panel.set_state(IDLE);
             lv_subject_set_int(&panel.progress_, 0);
             panel.follow_measured_lane();
         }},
        {"on_pa_cal_tool",
         [](lv_event_t* e) {
             // user_data carries the tool index as a string ("0".."3"), the same
             // convention as the tool offset panel's per-row buttons.
             const char* arg = static_cast<const char*>(lv_event_get_user_data(e));
             if (arg && *arg) {
                 auto& panel = get_global_pa_cal_panel();
                 if (panel.state_ == IDLE || panel.state_ == COMPLETE || panel.state_ == ERROR) {
                     const int tool = std::atoi(arg);
                     panel.selected_tool_ = tool;
                     // Pressure advance belongs to an extruder, and the firmware
                     // measures whichever one is mounted - so picking a tool here has to
                     // actually mount it, not just tint a chip.
                     panel.select_tool(tool);
                     panel.refresh_tools();
                     // A new tool means a new extruder and a new answer; a stale result
                     // card beside a different tool would be a lie.
                     if (panel.state_ != IDLE) {
                         panel.set_state(IDLE);
                     }
                 }
             }
         }},
        {"on_pa_cal_preset",
         [](lv_event_t* e) {
             const char* arg = static_cast<const char*>(lv_event_get_user_data(e));
             if (arg && *arg) {
                 auto& panel = get_global_pa_cal_panel();
                 if (panel.state_ == IDLE || panel.state_ == COMPLETE || panel.state_ == ERROR) {
                     const int slot = std::atoi(arg);
                     const std::string name = helix::presets::name(slot);
                     if (!name.empty()) {
                         panel.selected_preset_ = slot;
                         panel.filament_material_.clear();
                         panel.target_temp_ =
                             std::clamp(slot_nozzle_temp(slot), kTempMin, kTempMax);
                         panel.refresh_presets();
                         panel.update_temp_display();
                     }
                 }
             }
         }},
        {"on_pa_cal_temp_up",
         [](lv_event_t*) {
             auto& panel = get_global_pa_cal_panel();
             panel.step_temp(+kTempStep);
             // The temperature no longer matches the preset that set it.
             panel.selected_preset_ = -1;
             panel.refresh_presets();
             panel.update_temp_display();
         }},
        {"on_pa_cal_temp_down",
         [](lv_event_t*) {
             auto& panel = get_global_pa_cal_panel();
             panel.step_temp(-kTempStep);
             panel.selected_preset_ = -1;
             panel.refresh_presets();
             panel.update_temp_display();
         }},
    });
}

void PACalibrationPanel::deinit_subjects() {
    subjects_.deinit_all();
    subjects_initialized_ = false;
}

// LIFECYCLE

void PACalibrationPanel::on_activate() {
    OverlayBase::on_activate();

    // The chips must show what is actually mounted. A toolchange started from
    // here takes ~20s and is confirmed by the printer, not by the tap, so the
    // selection follows ToolState rather than leading it.
    // The lifetime is mandatory: without the subject owner's token the guard
    // never learns the subject died and reset() touches freed memory (#705).
    auto& tool_state = helix::ToolState::instance();
    active_tool_observer_ = helix::ui::observe<int>(
        tool_state.get_active_tool_subject(), this,
        [](PACalibrationPanel* self, int) { self->refresh_tools(); },
        tool_state.get_subjects_lifetime());
    // A load, unload or swap need not move the active tool.
    auto& ams = AmsState::instance();
    const auto on_lane = [](PACalibrationPanel* self, int) { self->refresh_tools(); };
    current_slot_observer_ = helix::ui::observe<int>(ams.get_current_slot_subject(), this, on_lane,
                                                     ams.get_subjects_lifetime());
    filament_loaded_observer_ = helix::ui::observe<int>(ams.get_filament_loaded_subject(), this,
                                                        on_lane, ams.get_subjects_lifetime());

    // A wake from the screensaver resumes what the screen showed: the run, its
    // result or its error, and the user's selection.
    if (take_wake()) {
        refresh_tools();
        if (state_ == HEATING) {
            arm_eta_timer();
            update_progress_display();
        }
        spdlog::debug("[{}] on_activate (wake, state={})", get_name(), static_cast<int>(state_));
        return;
    }

    // A run never survives leaving the screen, so opening it is always a clean
    // slate, except for the last measured value, which is the most useful
    // thing on the screen when coming back.
    attempts_seen_ = 0;
    set_state(IDLE);

    // Seed from the mounted tool exactly once, as the screen opens.
    refresh_tools(/*adopt_active=*/true);
    // A slot's Calibrate PA already chose the filament and its temperature.
    if (filament_material_.empty()) {
        adopt_loaded_preset();
    }
    refresh_presets();
    update_temp_display();
    refresh_intro();

    spdlog::debug("[{}] on_activate (tool={}, temp={})", get_name(), selected_tool_, target_temp_);
}

void PACalibrationPanel::on_deactivating(DeactivateReason reason) {
    active_tool_observer_.reset();
    current_slot_observer_.reset();
    filament_loaded_observer_.reset();
    // An idle screen is not a walk-away: the run keeps its heater and its
    // result wait, and the nozzle watch that starts the measurement stays on.
    // Only the remaining-time clock stops; the wake restarts it.
    if (reason == DeactivateReason::Suspended) {
        cancel_eta_timer();
        return;
    }
    // Leaving mid-run stops it: the machine is extruding, and a run nobody is
    // watching has no way to report anything.
    if (state_ == HEATING || state_ == MEASURING) {
        stop_run(/*user_requested=*/false);
    }
    stop_heat_tracking();
}

void PACalibrationPanel::before_disconnect() {
    // The run's restore goes out ahead of the heater off; Klipper runs both
    // behind whatever command is running.
    if (run_) {
        run_->before_disconnect();
        run_.reset();
    }
    heat_.before_disconnect();
    if (state_ != HEATING && state_ != MEASURING) {
        cancel_run_timer();
        return;
    }
    stop_heat_tracking();
    spdlog::info("[{}] Disconnecting mid-run", get_name());
    set_state(IDLE);
    lv_subject_set_int(&progress_, 0);
}

void PACalibrationPanel::send_heater_off(const std::string& heater) {
    if (auto* controller = get_temperature_controller()) {
        controller->set_target(heater, 0.0, {.toast = false});
    }
}

void PACalibrationPanel::abandon_run_heat() {
    if (prior_target_c_ != 0) {
        heat_.release(selected_heater());
        return;
    }
    heat_.turn_off();
}

void PACalibrationPanel::finish_run_heat() {
    heat_.turn_off();
}

void PACalibrationPanel::cleanup() {
    active_tool_observer_.reset();
    current_slot_observer_.reset();
    filament_loaded_observer_.reset();
    stop_heat_tracking();
    OverlayBase::cleanup();
}

// CAPABILITY

bool PACalibrationPanel::printer_supports_calibration() {
    return helix::pacal::is_supported(get_printer_state().get_discovery());
}

// TARGET COLUMN

void PACalibrationPanel::refresh_tools(bool adopt_active) {
    auto& tools = helix::ToolState::instance();
    const int count = std::min(tools.tool_count(), kMaxTools);
    const bool per_tool =
        helix::pacal::is_per_tool(get_printer_state().get_discovery()) && tools.is_multi_tool();

    // A picker the firmware cannot honour is worse than no picker: on a
    // whole-machine command the choice would silently do nothing.
    lv_subject_set_int(&multi_tool_, per_tool ? 1 : 0);
    lv_subject_set_int(&tool_count_, std::max(1, count));

    if (!per_tool) {
        // No picker: the run measures whatever is mounted, and on a lane system
        // the active tool is the loaded lane. A run keeps the tool it began on.
        if (state_ != HEATING && state_ != MEASURING) {
            selected_tool_ = std::max(0, tools.active_tool_index());
        }
    } else if (selected_tool_ >= count) {
        selected_tool_ = 0;
    }
    // Opening on the tool the machine already has mounted saves the common
    // case a tap and is what the user means by "this filament". Only on open,
    // though - see the note on the declaration.
    if (per_tool && adopt_active) {
        const int active = tools.active_tool_index();
        if (active >= 0 && active < count) {
            selected_tool_ = active;
        }
    }

    // The material each tool is loaded with. Context under the T number is what
    // makes "T1" mean "the PETG one", and a material name is short enough to
    // survive a chip barely 50px wide - a spool name ("Jet Black") is not, and
    // simply clipped. The tool->slot step goes through resolve_op_button_slot(),
    // the same resolver the filament panel's Load/Unload gating uses, so this
    // can never disagree with the rest of the app about which lane feeds a tool.
    AmsBackend* backend = AmsState::instance().get_backend();
    const AmsSystemInfo sys = backend ? backend->get_system_info() : AmsSystemInfo{};
    for (int i = 0; i < kMaxTools; ++i) {
        lv_subject_set_int(&tool_selected_[i], i == selected_tool_ ? 1 : 0);
        // Only when the filament system actually knows. An empty chip says
        // "no information", which is true; a guessed or stale material would
        // make T1 read as the PETG one when it is not.
        std::string sub;
        if (backend && i < count) {
            const int slot = helix::ui::resolve_op_button_slot(sys, i, tools.tool_count());
            if (const SlotInfo* info = sys.get_slot_global(slot)) {
                sub = info->material;
            }
        }
        lv_subject_set_string(&tool_sub_[i], sub.c_str());
    }
    follow_measured_lane();
    refresh_intro();
}

void PACalibrationPanel::refresh_presets() {
    for (int i = 0; i < kPresetSlots; ++i) {
        const std::string name = helix::presets::name(i);
        // Nozzle only. The shared preset_material_N_temps subject carries
        // "220°C / 60°C"; the bed is not part of this decision and would read
        // as noise beside a nozzle target.
        const int temp = name.empty() ? 0 : slot_nozzle_temp(i);
        lv_subject_set_string(
            &preset_temp_[i],
            temp ? fmt::format("{}°", helix::units::to_display_temp_whole(temp)).c_str() : "");
        lv_subject_set_int(&preset_selected_[i], i == selected_preset_ ? 1 : 0);
    }
}

void PACalibrationPanel::update_temp_display() {
    const bool chosen = target_temp_ != kTempNotChosen;
    const int shown = helix::units::to_display_temp_whole(target_temp_);
    lv_subject_set_string(&temp_display_, chosen ? fmt::format("{}°", shown).c_str() : "---");
    const std::string heat = chosen ? fmt::format(lv_tr("heats to {}°"), shown)
                                    : std::string(lv_tr("Pick the material below"));
    snprintf(intro_heat_buf_, sizeof(intro_heat_buf_), "%s", heat.c_str());
    lv_subject_set_string(&intro_heat_, intro_heat_buf_);
    char range[32];
    helix::ui::temperature::format_temperature_range(kTempMin, kTempMax, range, sizeof(range));
    lv_subject_set_string(&temp_note_, state_ == IDLE || state_ == COMPLETE || state_ == ERROR
                                           ? range
                                           : lv_tr("locked"));
}

// STATE

void PACalibrationPanel::set_state(State s) {
    state_ = s;
    lv_subject_set_int(&state_subject_, static_cast<int>(s));
    const bool running = s == HEATING || s == MEASURING;
    if (!running) {
        cancel_run_timer();
    }

    const bool live = (s == IDLE || s == COMPLETE || s == ERROR);
    lv_subject_set_int(&inputs_live_, live ? 1 : 0);

    update_action_button();
    update_phase_rows();
    update_temp_display();

    spdlog::debug("[{}] state -> {}", get_name(), static_cast<int>(s));
}

void PACalibrationPanel::update_action_button() {
    const bool running = (state_ == HEATING || state_ == MEASURING);
    lv_subject_set_int(&action_is_stop_, running ? 1 : 0);
    lv_subject_set_string(&action_text_, running ? lv_tr("Stop") : lv_tr("Start"));
}

void PACalibrationPanel::update_phase_rows() {
    lv_subject_set_string(&phase_name_[kPhaseHeat], lv_tr("Heat nozzle"));
    lv_subject_set_string(&phase_name_[kPhaseMeasure], lv_tr("Measure"));

    // 0 pending, 1 running, 2 done.
    int heat = 0;
    int measure = 0;
    if (state_ == HEATING) {
        heat = 1;
    } else if (state_ == MEASURING) {
        heat = 2;
        measure = 1;
    } else if (state_ == COMPLETE) {
        heat = 2;
        measure = 2;
    }
    lv_subject_set_int(&phase_state_[kPhaseHeat], heat);
    lv_subject_set_int(&phase_state_[kPhaseMeasure], measure);
}

std::optional<SlotInfo> PACalibrationPanel::measured_lane() const {
    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        return std::nullopt;
    }
    const AmsSystemInfo sys = backend->get_system_info();
    int index = -1;
    if (lv_subject_get_int(&multi_tool_) != 0) {
        // The tool->slot step is refresh_tools()'s, so the card and the tool
        // chips always agree.
        index = helix::ui::resolve_op_button_slot(sys, selected_tool_,
                                                  helix::ToolState::instance().tool_count());
    } else if (sys.filament_loaded) {
        // The active tool names a lane with the nozzle empty, and need not be the
        // one mapped to the loaded lane, so only the loaded lane says what a run
        // extrudes.
        index = sys.current_slot;
    }
    const SlotInfo* slot = sys.get_slot_global(index);
    if (!slot) {
        return std::nullopt;
    }
    SlotInfo lane = *slot;
    lane.global_index = index;
    return lane;
}

void PACalibrationPanel::step_temp(int delta) {
    const int from = target_temp_ == kTempNotChosen ? kTempDefault : target_temp_;
    target_temp_ = std::clamp(from + delta, kTempMin, kTempMax);
}

void PACalibrationPanel::follow_measured_lane() {
    const auto lane = measured_lane();
    if (!lane || state_ != IDLE) {
        return;
    }
    std::pair<int, std::string> now{lane->global_index, lane->material};
    if (now == preset_lane_) {
        return;
    }
    preset_lane_ = std::move(now);
    if (filament_material_.empty()) {
        adopt_loaded_preset();
        refresh_presets();
        update_temp_display();
    }
}

void PACalibrationPanel::adopt_loaded_preset() {
    const auto slot = measured_lane();
    if (!slot) {
        return;
    }
    selected_preset_ = helix::presets::slot_for_material(slot->material);
    // No preset: the temperature the spool itself states, or none.
    const int temp = selected_preset_ >= 0
                         ? slot_nozzle_temp(selected_preset_)
                         : helix::build_active_material(*slot).material_info.print_temp;
    target_temp_ = temp > 0 ? std::clamp(temp, kTempMin, kTempMax) : kTempNotChosen;
}

void PACalibrationPanel::refresh_intro() {
    // The filament on the tool being measured, when the filament system knows.
    const auto slot = measured_lane();
    const bool known = slot && !slot->material.empty();
    lv_subject_set_int(&has_filament_, known ? 1 : 0);
    if (known) {
        lv_subject_set_color(&filament_color_, lv_color_hex(slot->color_rgb));
    }
    const std::string name = !known ? std::string(lv_tr("Filament not known"))
                             : slot->color_name.empty()
                                 ? slot->material
                                 : fmt::format("{} · {}", slot->material, slot->color_name);
    snprintf(filament_name_buf_, sizeof(filament_name_buf_), "%s", name.c_str());
    lv_subject_set_string(&filament_name_, filament_name_buf_);

    // Where it is loaded, then the K it last measured.
    std::string sub = known ? fmt::format(lv_tr("Loaded from T{}"), selected_tool_)
                            : std::string(lv_tr("Pick the material below"));
    if (have_result_) {
        sub += " · " + fmt::format(lv_tr("last K {}"), format_k(result_k_));
    } else if (const auto when = helix::calibration::last_run_month_day("pressure_advance")) {
        sub += " · " + fmt::format(lv_tr("last measured {}"), *when);
    }
    snprintf(filament_sub_buf_, sizeof(filament_sub_buf_), "%s", sub.c_str());
    lv_subject_set_string(&filament_sub_, filament_sub_buf_);
}

// RUNNING

void PACalibrationPanel::confirm_and_start() {
    if (target_temp_ == kTempNotChosen) {
        ToastManager::instance().show(ToastSeverity::WARNING, lv_tr("Pick the material below"));
        return;
    }
    ensure_bed_clear_then(lifetime_.token(), [this]() { confirm_once_bed_clear(); });
}

void PACalibrationPanel::confirm_once_bed_clear() {
    if (state_ == HEATING || state_ == MEASURING) {
        return;
    }

    // One dialog, covering only what actually matters and what the machine
    // cannot check for itself. The plate must be ON - the opposite of the tool
    // offset screen, which is a real source of confusion for anyone who used
    // that one, so it is stated rather than implied.
    const std::string msg = fmt::format(
        "{}\n\n{}\n\n{}",
        lv_tr("Filament must be loaded in the extruder, and the "
              "build plate on with nothing in the way of the head."),
        lv_tr("The nozzle extrudes a few short test moves in a corner, away from the "
              "print area, and repeats until it agrees with itself."),
        fmt::format(fmt::runtime(helix::ui::tr_plural(nullptr, "At {}, about {} minutes.",
                                                      static_cast<uint64_t>(estimate_minutes()))),
                    helix::units::format_display_temp(target_temp_), estimate_minutes()));

    modal_confirm(lv_tr("Before starting"), msg.c_str(), ModalSeverity::Warning, lv_tr("Start"),
                  []() { get_global_pa_cal_panel().begin_run(); });
}

void PACalibrationPanel::begin_run() {
    if (!api_) {
        show_error("No connection to the printer.");
        return;
    }

    attempts_seen_ = 0;
    result_k_ = 0.0f;
    lv_subject_set_int(&progress_, 0);

    // The firmware command assumes a hot nozzle, so the heat-up is ours. Every
    // nozzle target in the app goes through TemperatureController - it is the
    // single authority, and a raw set_temperature() here would bypass the
    // clamping and bookkeeping every other surface relies on.
    auto* controller = get_temperature_controller();
    if (!controller) {
        show_error("Temperature control is unavailable.");
        return;
    }
    const std::string heater = selected_heater();
    // An off still owed on this heater means its live target is an earlier run's.
    const bool inherited_own_heat = heat_.owes_off(heater);
    lv_subject_t* prior_target =
        get_printer_state().temperature_state().get_extruder_target_subject(heater);
    prior_target_c_ =
        prior_target && !inherited_own_heat
            ? helix::temperature_rules::deci_to_degrees(lv_subject_get_int(prior_target))
            : 0;
    heat_.own(heater, target_temp_, /*hold=*/prior_target_c_ == 0);
    controller->set_target(heater, static_cast<double>(target_temp_));

    set_state(HEATING);
    lv_subject_set_string(&phase_label_, lv_tr("Heating nozzle"));
    lv_subject_set_string(
        &prog_foot_,
        lv_tr("Heating is nearly the whole wait. Leaving the screen now stops the run."));
    arm_run_timer(kHeatDeadlineMs);
    start_heat_tracking();
}

void PACalibrationPanel::begin_measure() {
    const auto& hw = get_printer_state().get_discovery();
    const auto traits = helix::pacal::traits(hw);
    if (!traits) {
        abandon_run_heat();
        show_error("This printer cannot measure pressure advance automatically.");
        return;
    }
    attempts_expected_ = traits->expected_attempts;

    // A firmware command may set a target of its own from here on. Klipper runs
    // one command at a time, so no other client's target can land before it ends
    // and an off waits behind it instead of cooling the nozzle under the firmware.
    // A run this app drives leaves the heater ours.
    if (traits->firmware_runs_procedure) {
        heat_.let_firmware_set(selected_heater());
    }

    set_state(MEASURING);
    arm_run_timer(traits->timeout_ms + kMeasureDeadlineGraceMs);
    phase_start_tick_ms_ = lv_tick_get();
    lv_subject_set_string(&phase_label_, lv_tr("Measuring"));
    lv_subject_set_string(&big_, "...");
    lv_subject_set_string(&big_sub_, lv_tr("K so far"));
    lv_subject_set_string(&prog_foot_,
                          lv_tr("The printer extrudes in a corner and repeats until the readings "
                                "agree. You do not judge anything by eye."));

    // tok.defer, not queue_update: these fire on the response thread and the
    // guard drops the call if the panel is gone before the main-thread drain.
    auto tok = lifetime_.token();
    helix::pacal::RunCallbacks callbacks;
    callbacks.on_result = [this, tok](float k) {
        tok.defer("PACalibrationPanel::on_result", [this, k]() { on_result(k); });
    };
    callbacks.on_error = [this, tok](const std::string& message) {
        tok.defer("PACalibrationPanel::on_error", [this, message]() { on_error(message); });
    };
    callbacks.on_attempt = [this, tok](const helix::pacal::Attempt& attempt) {
        tok.defer("PACalibrationPanel::on_attempt", [this, attempt]() { on_attempt(attempt); });
    };
    run_ = helix::pacal::start_run(*api_, api_->get_client(), hw,
                                   {selected_tool_, target_temp_, selected_heater()},
                                   std::move(callbacks));
    if (!run_) {
        abandon_run_heat();
        show_error("This printer cannot measure pressure advance automatically.");
    }
}

void PACalibrationPanel::stop_measurement() {
    if (run_) {
        run_->stop();
        run_.reset();
    }
}

int PACalibrationPanel::estimate_minutes() const {
    const auto traits = helix::pacal::traits(get_printer_state().get_discovery());
    return traits ? traits->estimate_minutes : helix::pacal::Traits{}.estimate_minutes;
}

void PACalibrationPanel::stop_run(bool user_requested) {
    if (state_ != HEATING && state_ != MEASURING) {
        return;
    }
    stop_heat_tracking();

    if (state_ == MEASURING) {
        const auto traits = helix::pacal::traits(get_printer_state().get_discovery());
        stop_measurement();
        // A firmware command cannot be interrupted, so the screen stops waiting
        // and the off is queued behind it. A run this app drives ends after the
        // step in flight, with the printer's state put back first.
        ToastManager::instance().show(
            ToastSeverity::INFO,
            traits && traits->firmware_runs_procedure
                ? lv_tr("The printer finishes this measurement on its own.")
                : lv_tr("Stopping after the current test line."),
            5000);
        abandon_run_heat();
    } else if (user_requested) {
        // Nothing was sent yet: the heat-up is ours, so it is ours to undo.
        finish_run_heat();
    } else {
        abandon_run_heat();
    }

    spdlog::info("[{}] Run stopped ({})", get_name(), user_requested ? "user" : "left screen");
    set_state(IDLE);
    lv_subject_set_int(&progress_, 0);
}

void PACalibrationPanel::on_result(float k) {
    // A result only belongs to the run this screen is waiting on.
    if (state_ != MEASURING) {
        return;
    }
    run_.reset();
    stop_heat_tracking();

    result_k_ = k;
    have_result_ = true;
    if (lv_subject_get_int(&multi_tool_) != 0) {
        const auto fed = AmsState::instance().lane_feeding_tool(selected_tool_);
        result_lane_ = fed ? std::optional<SlotInfo>(fed->info) : std::nullopt;
        if (result_lane_) {
            result_lane_->global_index = fed->slot;
        }
    } else {
        result_lane_ = measured_lane();
    }
    result_temp_ = target_temp_;
    // The lane's own name where its preset is the one picked: "ASA" measured on the
    // ABS/ASA preset is not ABS.
    const std::string lane_material = result_lane_ ? result_lane_->material : std::string();
    if (selected_preset_ >= 0) {
        result_material_ = helix::presets::slot_for_material(lane_material) == selected_preset_
                               ? lane_material
                               : helix::presets::name(selected_preset_);
    } else {
        result_material_ = filament_material_.empty() ? lane_material : filament_material_;
    }

    // The nozzle has no more work to do.
    finish_run_heat();

    const auto& hw = get_printer_state().get_discovery();
    // Whether the value already lives on the printer decides what the user has
    // left to do with it.
    const auto traits = helix::pacal::traits(hw);
    const helix::pacal::Kept kept = traits ? traits->kept : helix::pacal::Kept::Nothing;
    lv_subject_set_string(
        &keep_note_,
        kept == helix::pacal::Kept::Permanently
            ? lv_tr("The printer applied this value and keeps it for this tool.")
        : kept == helix::pacal::Kept::ThisSession
            ? lv_tr("The printer is using this value until Klipper restarts. To keep it, add it "
                    "as pressure_advance in this tool's extruder section of printer.cfg.")
            : lv_tr("Copy it into this filament's slicer profile. The printer keeps nothing."));

    // The kind lands inside a translated sentence, so it is translated too.
    const auto extruder_kind_label = [](const char* kind) -> const char* {
        return std::string_view(kind) == "direct drive" ? lv_tr("direct drive") : kind;
    };
    const bool plausible = helix::pacal::is_plausible(hw, k);
    const auto range = helix::pacal::sane_range(hw);

    lv_subject_set_string(&result_, format_k(k).c_str());
    lv_subject_set_int(&result_plausible_, plausible ? 1 : 0);
    lv_subject_set_string(
        &result_sanity_,
        plausible
            ? fmt::format(fmt::runtime(lv_tr("Typical for a {} extruder ({:.2f}-{:.2f}).")),
                          extruder_kind_label(range.extruder_kind), range.low, range.high)
                  .c_str()
            // The one judgement the machine cannot make for itself: a value
            // that parsed fine and is still wrong.
            : fmt::format(fmt::runtime(lv_tr("Outside the usual {:.2f}-{:.2f} for a {} extruder. "
                                             "Worth measuring again before trusting it.")),
                          range.low, range.high, extruder_kind_label(range.extruder_kind))
                  .c_str());

    lv_subject_set_int(&progress_, 100);
    refresh_intro();
    set_state(COMPLETE);
    store_result(traits ? traits->provider_id : std::string{});
    spdlog::info("[{}] Result K={:.4f} (plausible={})", get_name(), k, plausible);
}

void PACalibrationPanel::store_result(const std::string& provider_id) {
    result_spool_.reset();
    lane_target_ = result_lane_ ? helix::pa::lane_target(*result_lane_) : std::nullopt;
    lv_subject_set_int(&can_save_spool_, lane_target_ ? 1 : 0);
    lv_subject_set_string(&spool_text_, spool_status_text(std::nullopt).c_str());
    if (!api_) {
        return;
    }

    helix::calibration::CalibrationHistory::instance().record(
        *api_, "pressure_advance", fmt::format("K {}", helix::pa::format_k(result_k_)),
        {{"k", result_k_}});

    helix::pa::SavedK saved;
    saved.k = result_k_;
    saved.extruder = selected_heater();
    saved.material = result_material_;
    saved.nozzle_temp = result_temp_;
    saved.updated = helix::pa::utc_now_iso();
    saved.source = helix::pa::measured_source(provider_id);

    // The measured tool's own spool when the printer assigns spools per tool;
    // Spoolman's single active spool otherwise.
    helix::pa::find_result_spool(
        *api_, result_lane_ ? std::max(0, result_lane_->spoolman_id) : 0,
        object_lifetime_.bg_cb(
            "PACalibrationPanel::result_spool",
            [this, saved](helix::pa::SpoolLookup found, const std::optional<SpoolInfo>& spool) {
                // The API is gone once the client disconnected or the printer changed.
                if (api_) {
                    helix::pa::publish_result(*api_, helix::pa::with_spool(saved, spool));
                }
                // The screen may have moved on to another run since.
                if (state_ != COMPLETE || saved.k != result_k_) {
                    return;
                }
                result_spool_ = spool;
                lv_subject_set_string(&spool_text_, spool_status_text(found).c_str());
                lv_subject_set_int(&can_save_spool_,
                                   lane_target_ || found == helix::pa::SpoolLookup::Found ? 1 : 0);
            }));
}

std::string
PACalibrationPanel::spool_status_text(std::optional<helix::pa::SpoolLookup> found) const {
    const std::string lane_text =
        lane_target_ ? fmt::format(fmt::runtime(lv_tr("Saves to {}.")), lane_target_->label)
                     : std::string();
    if (!found) {
        return api_ ? (lane_text.empty() ? std::string(lv_tr("Looking for the active spool..."))
                                         : lane_text)
                    : lane_text;
    }
    switch (*found) {
    case helix::pa::SpoolLookup::Found:
        return fmt::format(fmt::runtime(lv_tr("Active spool: {}")), result_spool_->display_name());
    case helix::pa::SpoolLookup::NoSpool:
        return lane_text.empty() ? std::string(lv_tr("No active Spoolman spool.")) : lane_text;
    case helix::pa::SpoolLookup::Unavailable:
        return lane_text;
    }
    return {};
}

void PACalibrationPanel::save_to_spool() {
    const bool has_filament = result_spool_ && result_spool_->filament_id > 0;
    if (state_ != COMPLETE || (!lane_target_ && (!api_ || !has_filament))) {
        return;
    }
    lv_subject_set_int(&can_save_spool_, 0);
    helix::pa::SaveCallbacks done;
    done.saved =
        object_lifetime_.bg_cb("PACalibrationPanel::spool_saved", [this](const std::string& note) {
            lv_subject_set_string(&spool_text_, note.c_str());
        });
    done.spoolman_failed = object_lifetime_.bg_cb(
        "PACalibrationPanel::spool_save_failed", [this](const MoonrakerError& err) {
            lv_subject_set_int(&can_save_spool_, 1);
            helix::notify_error_tr(TR_NOOP("Failed to save to Spoolman: {}"), err);
        });
    done.lane_refused = [this]() { lv_subject_set_int(&can_save_spool_, 1); };
    helix::pa::save_result(api_, lane_target_, result_k_, helix::pa::nozzle_on(selected_heater()),
                           has_filament ? result_spool_ : std::nullopt, std::move(done));
}

void PACalibrationPanel::on_error(const std::string& message) {
    // An error only belongs to the run this screen is waiting on.
    if (state_ != MEASURING) {
        return;
    }
    run_.reset();
    stop_heat_tracking();
    finish_run_heat();
    show_error(message);
}

void PACalibrationPanel::on_attempt(const helix::pacal::Attempt& a) {
    if (state_ != MEASURING) {
        return;
    }
    const float k_so_far = a.k_tried;
    attempts_seen_ = a.index;
    if (a.expected > 0) {
        attempts_expected_ = a.expected;
    }
    lv_subject_set_string(&phase_meta_[kPhaseMeasure],
                          fmt::format(fmt::runtime(lv_tr("attempt {}")), a.index).c_str());

    // The candidate the printer is trying right now. Without it the big
    // readout sits empty for the whole measuring phase and a machine that is
    // deliberately repeating itself looks like a machine that has hung.
    if (k_so_far > 0.0f) {
        lv_subject_set_string(&big_, format_k(k_so_far).c_str());
    }
    update_progress_display();
}

void PACalibrationPanel::show_error(const std::string& message) {
    // A refusal is long, specific and the most valuable text on the screen. It
    // gets the whole stage, verbatim - never a truncated title.
    lv_subject_set_string(&error_title_, lv_tr("Run stopped"));
    lv_subject_set_string(&error_detail_, message.c_str());
    lv_subject_set_string(&error_hint_,
                          lv_tr("Nothing was changed. Temperature and material are kept, so a "
                                "retry is one tap."));
    lv_subject_set_int(&progress_, 0);
    set_state(ERROR);
    spdlog::warn("[{}] Run failed: {}", get_name(), message);
}

// HEATING

void PACalibrationPanel::start_heat_tracking() {
    stop_heat_tracking();

    auto& state = get_printer_state();
    lv_subject_t* temp_subj =
        state.temperature_state().get_extruder_temp_subject(selected_heater(), temp_lifetime_);
    if (!temp_subj) {
        spdlog::warn("[{}] No temperature subject for {}", get_name(), selected_heater());
        // Without a thermometer there is no way to know when to measure.
        abandon_run_heat();
        show_error("The printer is not reporting this tool's temperature.");
        return;
    }

    heat_start_temp_ = helix::temperature_rules::deci_to_degrees_f(lv_subject_get_int(temp_subj));
    phase_start_tick_ms_ = lv_tick_get();

    temp_observer_ = helix::ui::observe<int>(
        temp_subj, this, [](PACalibrationPanel* self, int value) { self->on_nozzle_temp(value); },
        temp_lifetime_);

    arm_eta_timer();
    update_progress_display();
}

void PACalibrationPanel::stop_heat_tracking() {
    // Lifetime BEFORE observer - CLAUDE.md mandatory ordering.
    temp_lifetime_.reset();
    temp_observer_.reset();
    cancel_eta_timer();
}

void PACalibrationPanel::cancel_run_timer() {
    helix::ui::lv_timer_cancel_safe(run_timer_);
    run_timer_ = nullptr;
}

void PACalibrationPanel::arm_run_timer(uint32_t ms) {
    cancel_run_timer();
    run_timer_ = lv_timer_create(on_run_timer, ms, this);
}

void PACalibrationPanel::on_run_timer(lv_timer_t* timer) {
    auto* self = static_cast<PACalibrationPanel*>(lv_timer_get_user_data(timer));
    if (self) {
        self->handle_run_timer();
    }
}

void PACalibrationPanel::handle_run_timer() {
    cancel_run_timer();
    if (state_ != HEATING && state_ != MEASURING) {
        return;
    }
    spdlog::warn("[{}] Run passed its deadline in state {}", get_name(), static_cast<int>(state_));
    stop_heat_tracking();
    stop_measurement();
    abandon_run_heat();
    show_error("The printer did not finish in time, so the run was stopped.");
}

void PACalibrationPanel::arm_eta_timer() {
    cancel_eta_timer();
    eta_timer_ = lv_timer_create(on_eta_tick, 1000, this);
}

void PACalibrationPanel::cancel_eta_timer() {
    // lv_timer_cancel_safe self-guards on lv_is_initialized() and neuters
    // rather than unlinking, so this is safe from the destructor and from
    // inside lv_timer_handler.
    helix::ui::lv_timer_cancel_safe(eta_timer_);
    eta_timer_ = nullptr;
}

void PACalibrationPanel::on_nozzle_temp(int temp_deci) {
    if (state_ != HEATING) {
        return;
    }
    const float temp = helix::temperature_rules::deci_to_degrees_f(temp_deci);

    lv_subject_set_string(&big_,
                          fmt::format("{}°", helix::units::to_display_temp_whole(temp)).c_str());
    // Spelled out, not "-> 245" and not an arrow glyph: U+2192 is not in the
    // baked Noto subset and drew as a tofu box.
    lv_subject_set_string(&big_sub_, fmt::format(fmt::runtime(lv_tr("target {}°")),
                                                 helix::units::to_display_temp_whole(target_temp_))
                                         .c_str());
    lv_subject_set_string(&phase_meta_[kPhaseHeat],
                          fmt::format("{}° / {}°", helix::units::to_display_temp_whole(temp),
                                      helix::units::to_display_temp_whole(target_temp_))
                              .c_str());
    update_progress_display();

    if (temp >= static_cast<float>(target_temp_) - kAtTargetToleranceC) {
        spdlog::info("[{}] At target ({:.1f}° >= {}°), starting measurement", get_name(), temp,
                     target_temp_);
        stop_heat_tracking();
        begin_measure();
    }
}

void PACalibrationPanel::on_eta_tick(lv_timer_t* timer) {
    auto* self = static_cast<PACalibrationPanel*>(lv_timer_get_user_data(timer));
    if (self) {
        self->update_progress_display();
    }
}

void PACalibrationPanel::update_progress_display() {
    if (state_ != HEATING && state_ != MEASURING) {
        return;
    }

    int remaining_s = 0;
    int pct = 0;

    if (state_ == HEATING) {
        // The shared thermal model already learns this machine's heat rate for
        // every other preheat in the app; forking an estimator here would make
        // two screens disagree about the same nozzle.
        auto& state = get_printer_state();
        lv_subject_t* temp_subj =
            state.temperature_state().get_extruder_temp_subject(selected_heater(), temp_lifetime_);
        const float temp =
            temp_subj ? helix::temperature_rules::deci_to_degrees_f(lv_subject_get_int(temp_subj))
                      : heat_start_temp_;
        const float heat_s = ThermalRateManager::instance().estimate_heating_seconds(
            selected_heater(), temp, static_cast<float>(target_temp_));
        remaining_s = static_cast<int>(heat_s) + kMeasureSecondsEstimate;

        // Heating owns the bar up to 80%: it is most of the wait, and a bar
        // that sprints to 90% then sits there is a worse lie than a slow one.
        const float span = static_cast<float>(target_temp_) - heat_start_temp_;
        const float done = span > 1.0f ? (temp - heat_start_temp_) / span : 1.0f;
        pct = static_cast<int>(std::clamp(done, 0.0f, 1.0f) * 80.0f);
    } else {
        const uint32_t elapsed_ms = lv_tick_elaps(phase_start_tick_ms_);
        remaining_s = kMeasureSecondsEstimate - static_cast<int>(elapsed_ms / 1000);
        // Attempts are the honest progress signal when the firmware reports
        // them; otherwise fall back to the clock.
        const float frac =
            attempts_expected_ > 0
                ? std::clamp(static_cast<float>(attempts_seen_) / attempts_expected_, 0.0f, 1.0f)
                : std::clamp(static_cast<float>(elapsed_ms) / (kMeasureSecondsEstimate * 1000.0f),
                             0.0f, 1.0f);
        pct = 80 + static_cast<int>(frac * 20.0f);
    }

    lv_subject_set_int(&progress_, std::clamp(pct, 0, 100));
    lv_subject_set_string(&remaining_, format_clock(std::max(0, remaining_s)).c_str());
}

void PACalibrationPanel::select_tool(int tool) {
    auto& tools = helix::ToolState::instance();
    if (tool < 0 || tool >= tools.tool_count()) {
        return;
    }
    if (tool == tools.active_tool_index()) {
        return; // already on the carriage; SELECT_TOOL would be a firmware no-op
    }

    AmsBackend* backend = AmsState::instance().get_backend();
    if (!backend) {
        // Nothing can mount a tool, so nothing should pretend to. The chip
        // selection stays where the printer actually is.
        spdlog::warn("[{}] No filament backend - cannot change tool", get_name());
        return;
    }

    // change_tool() is the same call the filament panel makes, so this cannot
    // disagree with the rest of the app about how a tool is mounted. It is
    // fire-and-forget: ToolState's active_tool subject is what confirms it, and
    // the chips follow that, not this call.
    spdlog::info("[{}] Changing to tool T{}", get_name(), tool);
    const AmsError err = backend->change_tool(tool);
    if (!err.success()) {
        helix::ui::notify_ams_error(err);
    }
}

std::string PACalibrationPanel::selected_heater() const {
    const auto& tools = helix::ToolState::instance().tools();
    if (selected_tool_ >= 0 && selected_tool_ < static_cast<int>(tools.size())) {
        return tools[selected_tool_].effective_heater();
    }
    return "extruder";
}

// EVENT TRAMPOLINES

int PACalibrationPanel::temp_for_filament(const std::string& material, int nozzle_temp_min,
                                          int nozzle_temp_max) {
    int temp = nozzle_temp_min > 0 && nozzle_temp_max >= nozzle_temp_min
                   ? (nozzle_temp_min + nozzle_temp_max) / 2
                   : material_nozzle_temp(material);
    temp = (temp + kTempStep / 2) / kTempStep * kTempStep;
    return std::clamp(temp, kTempMin, kTempMax);
}

void PACalibrationPanel::prepare_for_filament(const std::string& material, int nozzle_temp_min,
                                              int nozzle_temp_max) {
    if (state_ == HEATING || state_ == MEASURING) {
        return;
    }
    target_temp_ = temp_for_filament(material, nozzle_temp_min, nozzle_temp_max);
    filament_material_ = material;
    selected_preset_ = -1;
    for (int i = 0; i < helix::presets::kPresetCount; ++i) {
        if (!material.empty() &&
            helix::text_io::equals_ignore_case(helix::presets::name(i), material)) {
            selected_preset_ = i;
        }
    }
    if (subjects_initialized_) {
        refresh_presets();
        update_temp_display();
    }
}

void open_pa_cal_panel(lv_obj_t* parent_screen) {
    auto& panel = get_global_pa_cal_panel();
    panel.set_api(get_moonraker_api());
    panel.clear_filament();
    panel.show(parent_screen);
}

void open_pa_cal_panel_for_filament(lv_obj_t* parent_screen, const std::string& material,
                                    int nozzle_temp_min, int nozzle_temp_max) {
    auto& panel = get_global_pa_cal_panel();
    panel.set_api(get_moonraker_api());
    panel.prepare_for_filament(material, nozzle_temp_min, nozzle_temp_max);
    panel.show(parent_screen);
}

} // namespace helix::ui
