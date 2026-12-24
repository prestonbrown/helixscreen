// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_tune_overlay.h"

#include "ui_callback_helpers.h"

#if !defined(HELIX_PLATFORM_ESP32)
#include "lane_pa_applier.h"
#endif
#include "material_z_offset_state.h"
#include "pa_source.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_motion_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_temperature_state.h"
#if !defined(HELIX_PLATFORM_ESP32)
#include "ui_overlay_pa_tuning.h"
#endif

#include "ui_modal.h"
#include "ui_print_tune_detail_overlay.h"

#include "ams_state.h"
#include "core/observer_factory.h"
#include "display_numbering.h"
#include "display_settings_manager.h"
#include "filament_database.h"
#include "format_utils.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "printer_state.h"
#include "tool_state.h"
#include "tune_change_log.h"
#include "tune_controller.h"
#include "ui/ui_widget_helpers.h"
#include "z_offset_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace helix;

// CONSTRUCTOR / DESTRUCTOR

PrintTuneOverlay::~PrintTuneOverlay() {
    if (auto* changes = helix::lazy_global_if_exists<helix::tune::ChangeTracker>()) {
        changes->set_listener(nullptr);
    }
    // Clean up observers before subjects
    release_observers();

    // Clean up subjects
    if (subjects_initialized_) {
        subjects_.deinit_all();
        subjects_initialized_ = false;
    }

    spdlog::trace("[PrintTuneOverlay] Destroyed");
}

void PrintTuneOverlay::release_observers() {
    speed_observer_.reset();
    flow_observer_.reset();
    tools_version_observer_.reset();
    active_tool_observer_.reset();
    live_velocity_observer_.reset();
    max_velocity_observer_.reset();
    extruder_vel_observer_.reset();
    units_observer_.reset();
    pa_observer_.reset();
    pending_z_observer_.reset();
    per_head_z_observer_.reset();
}

void PrintTuneOverlay::on_ui_destroyed() {
    // The overlay's tree is gone; an inline section may still show the readouts.
    overlay_active_ = false;
    update_observers();
}

// SHOW / CREATE

void PrintTuneOverlay::show(lv_obj_t* parent_screen, IMoonrakerAPI* api,
                            PrinterState& printer_state) {
    api_ = api;
    printer_state_ = &printer_state;
    OverlayBase::show(parent_screen);
}

lv_obj_t* PrintTuneOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }
    setup_panel();
    return overlay_root_;
}

// INITIALIZATION

void PrintTuneOverlay::init_subjects() {
    UI_MANAGED_SUBJECT_STRING(tune_speed_subject_, tune_speed_buf_, "100%", "tune_speed_display",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_flow_subject_, tune_flow_buf_, "100%", "tune_flow_display",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_z_offset_subject_, tune_z_offset_buf_, "0.000mm",
                              "tune_z_offset_display", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_z_offset_microns_subject_, 0, "tune_z_offset_microns", subjects_);

    // Actual speed/flow display subjects (read-only, updated by observers)
    UI_MANAGED_SUBJECT_STRING(tune_actual_speed_subject_, tune_actual_speed_buf_, "",
                              "tune_actual_speed_display", subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_actual_flow_subject_, tune_actual_flow_buf_, "",
                              "tune_actual_flow_display", subjects_);

    UI_MANAGED_SUBJECT_STRING(tune_pa_subject_, tune_pa_buf_, "--", "tune_pa_display", subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_pa_source_subject_, tune_pa_source_buf_, "", "tune_pa_source",
                              subjects_);
    UI_MANAGED_SUBJECT_INT(tune_pa_source_known_subject_, 0, "tune_pa_source_known", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_pa_session_subject_, 0, "tune_pa_session_active", subjects_);

    // Which z-step amount is selected. Seeded from the last-persisted choice
    // rather than a hardcoded default so the panel reopens on the step the
    // user left it on.
    selected_z_step_idx_ = helix::zoffset::persisted_step_index();
    UI_MANAGED_SUBJECT_INT(z_step_selected_subject_, selected_z_step_idx_, "z_step_selected_idx",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(z_step_microns_subject_,
                           helix::zoffset::step_microns(selected_z_step_idx_),
                           "tune_z_step_microns", subjects_);

    // Which z-offset the direction buttons drive. Always starts machine-wide:
    // that is the only target every printer has.
    UI_MANAGED_SUBJECT_INT(z_tune_target_subject_, 0, "z_tune_target", subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_z_other_subject_, tune_z_other_buf_, "", "tune_z_other_display",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_z_offset_saved_subject_, tune_z_offset_saved_buf_, "",
                              "tune_z_offset_saved_text", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_z_offset_saved_visible_subject_, 0, "tune_z_offset_saved_visible",
                           subjects_);
    UI_MANAGED_SUBJECT_INT(tune_speed_changed_subject_, 0, "tune_speed_changed", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_flow_changed_subject_, 0, "tune_flow_changed", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_z_changed_subject_, 0, "tune_z_changed", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_pa_changed_subject_, 0, "tune_pa_changed", subjects_);
    UI_MANAGED_SUBJECT_INT(tune_any_changed_subject_, 0, "tune_any_changed", subjects_);

    UI_MANAGED_SUBJECT_STRING(tune_speed_step_subject_, tune_speed_step_buf_, "",
                              "tune_speed_step_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_flow_step_subject_, tune_flow_step_buf_, "",
                              "tune_flow_step_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(tune_z_step_subject_, tune_z_step_buf_, "", "tune_z_step_text",
                              subjects_);
    static constexpr const char* kChoiceNames[] = {"tune_step_choice_0", "tune_step_choice_1",
                                                   "tune_step_choice_2", "tune_step_choice_3"};
    for (size_t i = 0; i < std::size(kChoiceNames); ++i) {
        UI_MANAGED_SUBJECT_STRING(step_choice_subjects_[i], step_choice_bufs_[i], "",
                                  kChoiceNames[i], subjects_);
    }
    UI_MANAGED_SUBJECT_INT(step_choice_count_subject_, 0, "tune_step_choice_count", subjects_);
    UI_MANAGED_SUBJECT_INT(step_choice_selected_subject_, -1, "tune_step_choice_selected",
                           subjects_);
    publish_steps();

    UI_MANAGED_SUBJECT_STRING(tune_z_tool_label_subject_, tune_z_tool_label_buf_, "T0",
                              "tune_z_tool_label", subjects_);
}

void PrintTuneOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_tune_speed_step",
         [](lv_event_t* e) {
             if (auto dir = helix::ui::event_user_int(e))
                 get_print_tune_overlay().handle_rate_step(helix::tune::StepValue::Speed, *dir);
         }},
        {"on_tune_flow_step",
         [](lv_event_t* e) {
             if (auto dir = helix::ui::event_user_int(e))
                 get_print_tune_overlay().handle_rate_step(helix::tune::StepValue::Flow, *dir);
         }},
        {"on_tune_step_menu",
         [](lv_event_t* e) {
             if (auto stepper = helix::ui::event_user_int(e))
                 get_print_tune_overlay().handle_step_menu(static_cast<Stepper>(*stepper),
                                                           lv_event_get_current_target_obj(e));
         }},
        {"on_tune_open_z",
         [](lv_event_t*) {
             auto& tune = get_print_tune_overlay();
             if (tune.printer_state_) {
                 tune.show_z(tune.parent_screen_, tune.api_, *tune.printer_state_);
             }
         }},
        {"on_tune_open_pa",
         [](lv_event_t*) {
             auto& tune = get_print_tune_overlay();
             if (tune.printer_state_) {
                 tune.show_pa(tune.parent_screen_, tune.api_, *tune.printer_state_);
             }
         }},
        {"on_tune_reset_z", [](lv_event_t*) { get_print_tune_overlay().handle_reset_z(); }},
        {"on_tune_reset_pa", [](lv_event_t*) { get_print_tune_overlay().handle_reset_pa(); }},
        {"on_tune_reset_clicked", [](lv_event_t*) { get_print_tune_overlay().handle_reset(); }},
        {"on_tune_pa_adjust",
         [](lv_event_t* e) {
             if (auto steps = helix::ui::event_user_int(e))
                 get_print_tune_overlay().handle_pa_adjust(*steps);
         }},
        {"on_tune_pa_source_help",
         [](lv_event_t*) { get_print_tune_overlay().handle_pa_source_help(); }},
        {"on_tune_open_pa_tuner",
         [](lv_event_t*) { get_print_tune_overlay().handle_open_pa_tuner(); }},
        {"on_tune_units_toggle",
         [](lv_event_t*) {
             auto& settings = helix::DisplaySettingsManager::instance();
             settings.set_speed_flow_physical_units(!settings.get_speed_flow_physical_units());
         }},
        // Z-offset step amount selector (user_data = index "0"-"3")
        {"on_tune_z_step",
         [](lv_event_t* e) {
             if (auto idx = helix::ui::event_user_int(e))
                 get_print_tune_overlay().handle_z_step_select(*idx);
         }},
        {"on_tune_z_target",
         [](lv_event_t* e) {
             if (auto target = helix::ui::event_user_int(e))
                 get_print_tune_overlay().handle_z_target_select(*target);
         }},
        // Z-offset direction adjust (user_data = "-1" closer or "1" farther)
        {"on_tune_z_adjust",
         [](lv_event_t* e) {
             if (auto dir = helix::ui::event_user_int(e))
                 get_print_tune_overlay().handle_z_adjust(*dir);
         }},
    });
    helix::ui::TuneStepMenu::register_callbacks();
    helix::tune::ChangeTracker::instance().set_listener([this]() { publish_changes(); });
}

// LIFECYCLE HOOKS

void PrintTuneOverlay::on_activate() {
    OverlayBase::on_activate();
    overlay_active_ = true;
    begin_session();
    spdlog::debug("[PrintTuneOverlay] Activated - synced to state");
}

void PrintTuneOverlay::set_detail_active(bool shown) {
    detail_active_ = shown;
    if (shown) {
        begin_session();
    } else {
        update_observers();
    }
}

void PrintTuneOverlay::begin_session() {
    if (!subjects_initialized_) {
        return;
    }
    update_observers();
    sync_to_state();
#if !defined(HELIX_PLATFORM_ESP32)
    lv_subject_set_int(&tune_pa_session_subject_,
                       helix::ui::get_global_pa_tuning_overlay().session_active() ? 1 : 0);
    // The line naming where the K came from needs the config's and the filament's K, which
    // only a lookup knows at idle.
    helix::lane_pa::applier().refresh_lookups(api_, [this]() {
        if (overlay_active_ || detail_active_) {
            update_pa_display();
        }
    });
#endif
}

void PrintTuneOverlay::show_z(lv_obj_t* parent_screen, IMoonrakerAPI* api,
                              PrinterState& printer_state) {
    prepare_inline(api, printer_state, parent_screen);
    helix::lazy_global<helix::ui::PrintTuneZOverlay>("PrintTuneZOverlay").show(parent_screen);
}

void PrintTuneOverlay::show_pa(lv_obj_t* parent_screen, IMoonrakerAPI* api,
                               PrinterState& printer_state) {
    prepare_inline(api, printer_state, parent_screen);
    helix::lazy_global<helix::ui::PrintTunePaOverlay>("PrintTunePaOverlay").show(parent_screen);
}

void PrintTuneOverlay::on_deactivating(DeactivateReason) {
    overlay_active_ = false;
    update_observers();
    spdlog::debug("[PrintTuneOverlay] Deactivated");
}

void PrintTuneOverlay::setup_panel() {
    spdlog::debug("[PrintTuneOverlay] Panel setup complete");
}

void PrintTuneOverlay::prepare_inline(helix::IMoonrakerAPI* api, helix::PrinterState& printer_state,
                                      lv_obj_t* parent_screen) {
    api_ = api;
    printer_state_ = &printer_state;
    if (parent_screen) {
        parent_screen_ = parent_screen;
    }
    if (!subjects_initialized_) {
        init_subjects();
        subjects_initialized_ = true;
    }
    register_callbacks();
}

void PrintTuneOverlay::activate_inline(lv_obj_t* section) {
    if (!subjects_initialized_) {
        return; // prepare_inline() never ran: nothing binds the section
    }
    inline_root_ = section;
    update_observers();
    sync_to_state();
#if !defined(HELIX_PLATFORM_ESP32)
    lv_subject_set_int(&tune_pa_session_subject_,
                       helix::ui::get_global_pa_tuning_overlay().session_active() ? 1 : 0);
#endif
}

void PrintTuneOverlay::deactivate_inline() {
    inline_root_.reset();
    update_observers();
}

void PrintTuneOverlay::update_observers() {
    if (overlay_active_ || detail_active_ || inline_root_.get()) {
        install_observers();
    } else {
        release_observers();
    }
}

void PrintTuneOverlay::install_observers() {
    // Observe speed-related subjects for the live speed/flow readouts
    if (printer_state_) {
        speed_observer_ = helix::ui::observe<int>(
            printer_state_->motion_state().get_speed_factor_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->follow_reported_rates(); },
            printer_state_->get_subjects_lifetime());
        flow_observer_ = helix::ui::observe<int>(
            printer_state_->motion_state().get_flow_factor_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->follow_reported_rates(); },
            printer_state_->get_subjects_lifetime());
        live_velocity_observer_ = helix::ui::observe<int>(
            printer_state_->motion_state().get_live_velocity_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->follow_reported_rates(); },
            printer_state_->get_subjects_lifetime());
        max_velocity_observer_ = helix::ui::observe<int>(
            printer_state_->motion_state().get_max_velocity_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->follow_reported_rates(); },
            printer_state_->get_subjects_lifetime());
        extruder_vel_observer_ = helix::ui::observe<int>(
            printer_state_->motion_state().get_live_extruder_velocity_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->follow_reported_rates(); },
            printer_state_->get_subjects_lifetime());
        // The babystep total moves without the live offset at a print start
        // and after a save, and the readout leads with it on some printers.
        pending_z_observer_ = helix::ui::observe<int>(
            printer_state_->motion_state().get_pending_z_offset_delta_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->update_tool_z_displays(); },
            printer_state_->get_subjects_lifetime());
        per_head_z_observer_ = helix::ui::observe<int>(
            printer_state_->profile_state().get_z_offset_reapplied_per_head_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->update_tool_z_displays(); },
            printer_state_->get_subjects_lifetime());
        pa_observer_ = helix::ui::observe<int>(
            printer_state_->temperature_state().get_active_extruder_pressure_advance_subject(),
            this, [](PrintTuneOverlay* self, int /*value*/) { self->update_pa_display(); },
            printer_state_->get_subjects_lifetime());
    }
    auto& display_settings = DisplaySettingsManager::instance();
    units_observer_ = helix::ui::observe<int>(
        display_settings.subject_speed_flow_physical_units(), this,
        [](PrintTuneOverlay* self, int /*value*/) { self->update_display(); },
        display_settings.get_subjects_lifetime());

    // Per-tool z-offset. ToolState's lifetime is passed on every one of these:
    // it is a singleton whose deinit_subjects() frees the observer nodes, and a
    // guard without the token would call lv_observer_delete() on freed memory
    // (CLAUDE.md rule 4).
    {
        auto& ts = helix::ToolState::instance();
        const auto ts_lifetime = ts.get_subjects_lifetime();
        // The offsets live in tools_, so tools_version_, bumped on every
        // change to them, is the re-render trigger for the per-tool Z
        // readouts.
        tools_version_observer_ = helix::ui::observe<int>(
            ts.get_tools_version_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) { self->update_tool_z_displays(); },
            ts_lifetime);
        active_tool_observer_ = helix::ui::observe<int>(
            ts.get_active_tool_subject(), this,
            [](PrintTuneOverlay* self, int /*value*/) {
                self->update_tool_z_displays();
                self->publish_changes();
            },
            ts_lifetime);
    }
}

void PrintTuneOverlay::sync_to_state() {
    if (!printer_state_) {
        return;
    }

    int speed = lv_subject_get_int(printer_state_->motion_state().get_speed_factor_subject());
    int flow = lv_subject_get_int(printer_state_->motion_state().get_flow_factor_subject());

    speed_percent_ = speed;
    flow_percent_ = flow;
    rate_sent_ms_.reset();
    speed_at_100_.reset();
    flow_at_100_.reset();
    update_display();

    // Sync Z offset from PrinterState. Firmware that persists the offset itself
    // (ZMOD) zeroes the live one outside a print, so adjusting from it while idle
    // would baby-step away from a phantom zero.
    int z_offset_microns = helix::zoffset::displayed_z_offset_microns(*printer_state_);
    update_z_offset_display(z_offset_microns);
    // Opening the overlay starts a new tuning session; travel is bounded from here.
    session_base_z_offset_ = current_z_offset_;

    update_pa_display();
    publish_steps();
    publish_changes();

    spdlog::debug("[PrintTuneOverlay] Synced to state: speed={}%, flow={}%", speed, flow);
}

// DISPLAY UPDATES

void PrintTuneOverlay::update_display() {
    if (!subjects_initialized_) {
        return;
    }

    int live_velocity = 0;
    int max_velocity = 0;
    int vel_centimm = 0;
    float diameter_mm = filament::kDefaultDiameterMm;
    if (printer_state_) {
        diameter_mm = printer_state_->get_discovery().filament_diameter_mm();
        live_velocity =
            lv_subject_get_int(printer_state_->motion_state().get_live_velocity_subject());
        max_velocity =
            lv_subject_get_int(printer_state_->motion_state().get_max_velocity_subject());
        vel_centimm =
            lv_subject_get_int(printer_state_->motion_state().get_live_extruder_velocity_subject());
    }

    const auto percent = helix::tune::status_speed_flow_text(false, speed_percent_, flow_percent_,
                                                             0, 0, diameter_mm);
    const auto live = helix::tune::status_speed_flow_text(true, speed_percent_, flow_percent_,
                                                          live_velocity, vel_centimm, diameter_mm);

    // The same preference Print Status shows decides which of each pair leads.
    // As the secondary readout, live speed carries the machine limit and an
    // idle extruder's flow is left blank rather than showing 0.0.
    if (DisplaySettingsManager::instance().get_speed_flow_physical_units()) {
        std::snprintf(tune_speed_buf_, sizeof(tune_speed_buf_), "%s", live.speed.c_str());
        std::snprintf(tune_flow_buf_, sizeof(tune_flow_buf_), "%s", live.flow.c_str());
        std::snprintf(tune_actual_speed_buf_, sizeof(tune_actual_speed_buf_), "%s",
                      percent.speed.c_str());
        std::snprintf(tune_actual_flow_buf_, sizeof(tune_actual_flow_buf_), "%s",
                      percent.flow.c_str());
    } else {
        std::snprintf(tune_speed_buf_, sizeof(tune_speed_buf_), "%s", percent.speed.c_str());
        std::snprintf(tune_flow_buf_, sizeof(tune_flow_buf_), "%s", percent.flow.c_str());
        if (max_velocity > 0) {
            std::snprintf(tune_actual_speed_buf_, sizeof(tune_actual_speed_buf_), "%d / %d mm/s",
                          live_velocity, max_velocity);
        } else {
            std::snprintf(tune_actual_speed_buf_, sizeof(tune_actual_speed_buf_), "%s",
                          live.speed.c_str());
        }
        if (helix::tune::volumetric_flow_mm3_s(vel_centimm, diameter_mm) >= 0.1) {
            std::snprintf(tune_actual_flow_buf_, sizeof(tune_actual_flow_buf_), "%s",
                          live.flow.c_str());
        } else {
            tune_actual_flow_buf_[0] = '\0';
        }
    }
    lv_subject_set_string(&tune_speed_subject_, tune_speed_buf_);
    lv_subject_set_string(&tune_flow_subject_, tune_flow_buf_);
    lv_subject_set_string(&tune_actual_speed_subject_, tune_actual_speed_buf_);
    lv_subject_set_string(&tune_actual_flow_subject_, tune_actual_flow_buf_);
    note_rate_reference();
    publish_steps();
    publish_changes();
}

// STEP SIZES

void PrintTuneOverlay::note_rate_reference() {
    if (!printer_state_) {
        return;
    }
    auto& motion = printer_state_->motion_state();
    if (!speed_at_100_) {
        speed_at_100_ = motion.recent_print_speed_at_100();
    }
    if (!flow_at_100_) {
        if (const auto filament = motion.recent_extrude_speed_at_100()) {
            flow_at_100_ = *filament * filament::cross_section_mm2(
                                           printer_state_->get_discovery().filament_diameter_mm());
        }
    }
}

bool PrintTuneOverlay::steps_are_physical(helix::tune::StepValue value) const {
    // Klipper takes a percentage, so a step in mm/s needs a rate to be a share of; with nothing
    // printed yet there is none and the steps are the percent ones.
    return DisplaySettingsManager::instance().get_speed_flow_physical_units() &&
           (value == helix::tune::StepValue::Speed ? speed_at_100_ : flow_at_100_).has_value();
}

int PrintTuneOverlay::step_percent_now(helix::tune::StepValue value) const {
    const int pick = helix::tune::step_pick(value);
    if (!steps_are_physical(value)) {
        return helix::tune::kPercentSteps[pick];
    }
    return value == helix::tune::StepValue::Speed
               ? helix::tune::physical_step_percent(helix::tune::kSpeedStepsMmS[pick],
                                                    *speed_at_100_)
               : helix::tune::physical_step_percent(helix::tune::kFlowStepsMm3S[pick],
                                                    *flow_at_100_);
}

std::string PrintTuneOverlay::step_label(helix::tune::StepValue value, int pick,
                                         bool with_unit) const {
    char text[24];
    if (!steps_are_physical(value)) {
        std::snprintf(text, sizeof(text), "%d%%", helix::tune::kPercentSteps[pick]);
    } else if (value == helix::tune::StepValue::Speed) {
        std::snprintf(text, sizeof(text), with_unit ? "%.0f mm/s" : "%.0f",
                      helix::tune::kSpeedStepsMmS[pick]);
    } else {
        std::snprintf(text, sizeof(text), with_unit ? "%.1f mm\xC2\xB3/s" : "%.1f",
                      helix::tune::kFlowStepsMm3S[pick]);
    }
    return text;
}

void PrintTuneOverlay::publish_steps() {
    if (!tune_z_step_subject_.is_live()) {
        return;
    }
    using helix::tune::StepValue;
    const auto publish = [](helix::Subject& subject, const std::string& text) {
        if (text != lv_subject_get_string(&subject)) {
            lv_subject_set_string(&subject, text.c_str());
        }
    };
    publish(tune_speed_step_subject_,
            step_label(StepValue::Speed, helix::tune::step_pick(StepValue::Speed), false));
    publish(tune_flow_step_subject_,
            step_label(StepValue::Flow, helix::tune::step_pick(StepValue::Flow), false));
    publish(tune_z_step_subject_,
            fmt::format("{:g}", helix::zoffset::kZStepAmountsMm[selected_z_step_idx_]));
}

void PrintTuneOverlay::handle_step_menu(Stepper stepper, lv_obj_t* anchor) {
    if (!anchor || step_menu_.is_visible()) {
        return;
    }
    std::vector<std::string> choices;
    int selected = selected_z_step_idx_;
    if (stepper == Stepper::Z) {
        for (const double amount : helix::zoffset::kZStepAmountsMm) {
            choices.push_back(fmt::format("{:g} mm", amount));
        }
    } else {
        const auto value = stepper == Stepper::Speed ? helix::tune::StepValue::Speed
                                                     : helix::tune::StepValue::Flow;
        selected = helix::tune::step_pick(value);
        for (int pick = 0; pick < helix::tune::kStepPickCount; ++pick) {
            choices.push_back(step_label(value, pick, true));
        }
    }
    for (size_t i = 0; i < choices.size() && i < std::size(step_choice_subjects_); ++i) {
        lv_subject_set_string(&step_choice_subjects_[i], choices[i].c_str());
    }
    lv_subject_set_int(&step_choice_count_subject_, static_cast<int>(choices.size()));
    lv_subject_set_int(&step_choice_selected_subject_, selected);
    step_menu_.set_action_callback([this](int action, int item) {
        if (action != helix::ui::ContextMenu::kActionCancelled) {
            handle_step_pick(static_cast<Stepper>(item), action);
        }
    });
    step_menu_.show_below_widget(lv_obj_get_screen(anchor), static_cast<int>(stepper), anchor);
}

void PrintTuneOverlay::handle_step_pick(Stepper stepper, int pick) {
    if (stepper == Stepper::Z) {
        handle_z_step_select(pick);
        return;
    }
    helix::tune::set_step_pick(stepper == Stepper::Speed ? helix::tune::StepValue::Speed
                                                         : helix::tune::StepValue::Flow,
                               pick);
    publish_steps();
}

void PrintTuneOverlay::handle_rate_step(helix::tune::StepValue value, int direction) {
    const int delta = direction * step_percent_now(value);
    if (value == helix::tune::StepValue::Speed) {
        handle_speed_adjust(delta);
    } else {
        handle_flow_adjust(delta);
    }
}

// CHANGES SINCE THE PRINT'S OWN VALUES

namespace {

/// Klipper reports K as a float; below this the two are the same K.
constexpr float kSameK = 0.00005f;

/// The offset tool the active tool's own Z belongs to.
int active_offset_tool() {
    auto& tools = helix::ToolState::instance();
    return tools.offset_tool_for(lv_subject_get_int(tools.get_active_tool_subject()));
}

} // namespace

void PrintTuneOverlay::publish_changes() {
    if (!subjects_initialized_ || !printer_state_) {
        return;
    }
    const auto& log = helix::tune::ChangeTracker::instance().log();
    const bool speed = log.speed_before() && *log.speed_before() != speed_percent_;
    const bool flow = log.flow_before() && *log.flow_before() != flow_percent_;
    const bool z = log.z_moved() != 0 || log.tool_z_moved(active_offset_tool()) != 0;
    auto& temps = printer_state_->temperature_state();
    const auto k_before = log.pressure_advance_before(temps.active_extruder_name());
    const auto k_now = temps.extruder_pressure_advance(temps.active_extruder_name());
    const bool pa = k_before && k_now && std::abs(*k_before - *k_now) > kSameK;
    lv_subject_set_int(&tune_speed_changed_subject_, speed);
    lv_subject_set_int(&tune_flow_changed_subject_, flow);
    lv_subject_set_int(&tune_z_changed_subject_, z);
    lv_subject_set_int(&tune_pa_changed_subject_, pa);
    lv_subject_set_int(&tune_any_changed_subject_, speed || flow || z || pa);
}

void PrintTuneOverlay::follow_reported_rates() {
    const int speed = lv_subject_get_int(printer_state_->motion_state().get_speed_factor_subject());
    const int flow = lv_subject_get_int(printer_state_->motion_state().get_flow_factor_subject());
    // Until the printer answers the user's last tap, its reports carry older values, and the
    // next tap would step from one of those.
    if (rate_sent_ms_ && (speed != speed_percent_ || flow != flow_percent_) &&
        lv_tick_elaps(*rate_sent_ms_) < kRateEchoMs) {
        update_display();
        return;
    }
    rate_sent_ms_.reset();
    speed_percent_ = speed;
    flow_percent_ = flow;
    update_display();
}

void PrintTuneOverlay::update_z_offset_display(int microns) {
    // Update display from PrinterState (microns -> mm). Deliberately does NOT
    // re-baseline the travel guard: PrintStatusPanel calls this from a
    // gcode_z_offset observer, which our own adjust fires, so re-baselining
    // here would reset the guard after every single step.
    current_z_offset_ = microns / 1000.0;

    if (subjects_initialized_) {
        // Not written directly: with the tool target selected the heading
        // belongs to the tool, and clobbering it here would put the
        // machine-wide value back under a T<n> label.
        update_tool_z_displays();
    }

    spdlog::trace("[PrintTuneOverlay] Z-offset display updated: {}um ({}mm)", microns,
                  current_z_offset_);
}

// EVENT HANDLERS

void PrintTuneOverlay::handle_speed_adjust(int delta) {
    const int next = helix::tune::step_speed_percent(speed_percent_, delta);
    if (next == speed_percent_) {
        return;
    }
    helix::tune::ChangeTracker::instance().edit(
        [&](helix::tune::ChangeLog& log) { log.note_speed(speed_percent_); });
    speed_percent_ = next;
    rate_sent_ms_ = lv_tick_get();
    update_display();
    helix::tune::set_speed_percent(api_, speed_percent_);
}

void PrintTuneOverlay::handle_flow_adjust(int delta) {
    const int next = helix::tune::step_flow_percent(flow_percent_, delta);
    if (next == flow_percent_) {
        return;
    }
    helix::tune::ChangeTracker::instance().edit(
        [&](helix::tune::ChangeLog& log) { log.note_flow(flow_percent_); });
    flow_percent_ = next;
    rate_sent_ms_ = lv_tick_get();
    update_display();
    helix::tune::set_flow_percent(api_, flow_percent_);
}

void PrintTuneOverlay::update_pa_display() {
    if (!subjects_initialized_ || !printer_state_) {
        return;
    }
    const int value = lv_subject_get_int(
        printer_state_->temperature_state().get_active_extruder_pressure_advance_subject());
    lv_strlcpy(tune_pa_buf_, helix::tune::pressure_advance_text(value).c_str(),
               sizeof(tune_pa_buf_));
    lv_subject_set_string(&tune_pa_subject_, tune_pa_buf_);

    lv_strlcpy(tune_pa_source_buf_, pa_source_text().c_str(), sizeof(tune_pa_source_buf_));
    lv_subject_set_string(&tune_pa_source_subject_, tune_pa_source_buf_);
    lv_subject_set_int(&tune_pa_source_known_subject_, tune_pa_source_buf_[0] != '\0' ? 1 : 0);
    publish_changes();
}

std::string PrintTuneOverlay::pa_source_text() const {
    auto& temperature = printer_state_->temperature_state();
    const std::string& extruder = temperature.active_extruder_name();
    const std::optional<float> live = temperature.extruder_pressure_advance(extruder);
    if (!live || temperature.extruder_pa_model(extruder).nonlinear()) {
        return {};
    }
    helix::pa_source::Inputs in;
    in.live_k = *live;
    in.printing = job_holds_machine(printer_state_->print_state().get_print_lifecycle());
#if !defined(HELIX_PLATFORM_ESP32)
    // The firmware has no job table to know the file or the config by.
    auto& applier = helix::lane_pa::applier();
    in.job_sets_pa = applier.job_sets_pressure_advance();
    in.config_k = applier.config_k(extruder);
#endif

    auto& ams = AmsState::instance();
    const auto* tool = helix::ToolState::instance().active_tool();
    const auto lane = tool ? ams.lane_feeding_tool(tool->index) : std::nullopt;
    if (lane && lane->info.is_present() && ams.get_backend() != nullptr) {
        in.lane_k = lane->info.pressure_advance;
        in.lane_label = helix::ui::backend_lane_label(*ams.get_backend(), lane->slot);
#if !defined(HELIX_PLATFORM_ESP32)
        in.filament_k = applier.filament_k(lane->info.spoolman_id);
#endif
        in.material = lane->info.material;
        in.material_k =
            helix::material_zoffset::MaterialZOffsetState::instance().pa_k_for(lane->info.material);
    }
    return helix::pa_source::source_label(helix::pa_source::classify(in));
}

void PrintTuneOverlay::handle_pa_source_help() {
    helix::ui::modal_alert(lv_tr("Where this pressure advance came from"),
                           lv_tr("The print file wins for the whole print.\n"
                                 "Then the lane, then Spoolman, then the material, then the "
                                 "printer config.\n"
                                 "\"Set by hand\": changed here or from another screen."),
                           ModalSeverity::Info);
}

void PrintTuneOverlay::handle_pa_adjust(int steps) {
    if (!printer_state_) {
        return;
    }
#if !defined(HELIX_PLATFORM_ESP32)
    // During a tuning run the nudge is the tuner's: it stops the ramp, which
    // would otherwise overwrite this value at the next band.
    if (helix::ui::get_global_pa_tuning_overlay().nudge_by(steps * helix::tune::kPaTuneStep)) {
        return;
    }
#endif
    auto& temps = printer_state_->temperature_state();
    const auto current = helix::tune::pressure_advance_from_subject(
        lv_subject_get_int(temps.get_active_extruder_pressure_advance_subject()));
    if (!current) {
        return; // nothing reported yet: a nudge would be relative to a guess
    }
    helix::tune::ChangeTracker::instance().edit([&](helix::tune::ChangeLog& log) {
        log.note_pressure_advance(temps.active_extruder_name(), *current);
    });
    // The readout follows the printer's report, not this request.
    helix::tune::set_pressure_advance(api_, temps.active_extruder_name(),
                                      *current + steps * helix::tune::kPaTuneStep);
}

void PrintTuneOverlay::set_pa_session_active(bool active) {
    if (subjects_initialized_) {
        lv_subject_set_int(&tune_pa_session_subject_, active ? 1 : 0);
    }
}

void PrintTuneOverlay::handle_open_pa_tuner() {
#if !defined(HELIX_PLATFORM_ESP32)
    auto& tuner = helix::ui::get_global_pa_tuning_overlay();
    if (tuner.session_active()) {
        tuner.set_api(api_);
        tuner.show(parent_screen_);
    }
#endif
}

void PrintTuneOverlay::handle_reset() {
    auto& changes = helix::tune::ChangeTracker::instance();
    const auto speed = changes.log().speed_before();
    const auto flow = changes.log().flow_before();
    changes.edit([](helix::tune::ChangeLog& log) {
        log.forget_speed();
        log.forget_flow();
    });
    if (speed && *speed != speed_percent_) {
        speed_percent_ = *speed;
        rate_sent_ms_ = lv_tick_get();
        helix::tune::set_speed_percent(api_, speed_percent_);
    }
    if (flow && *flow != flow_percent_) {
        flow_percent_ = *flow;
        rate_sent_ms_ = lv_tick_get();
        helix::tune::set_flow_percent(api_, flow_percent_);
    }
    update_display();
    handle_reset_pa();
    handle_reset_z();
}

void PrintTuneOverlay::handle_reset_pa() {
    if (!printer_state_) {
        return;
    }
    auto& changes = helix::tune::ChangeTracker::instance();
    const std::string extruder = printer_state_->temperature_state().active_extruder_name();
    const auto before = changes.log().pressure_advance_before(extruder);
    if (!before) {
        return;
    }
    changes.edit([&](helix::tune::ChangeLog& log) { log.forget_pressure_advance(extruder); });
    helix::tune::set_pressure_advance(api_, extruder, *before);
}

void PrintTuneOverlay::handle_reset_z() {
    if (!printer_state_) {
        return;
    }
    auto& changes = helix::tune::ChangeTracker::instance();
    if (const int moved = changes.log().z_moved(); moved != 0) {
        // One relative step back. The travel guard bounds runs of taps from where a screen
        // opened; this ends where the user started, so it is measured from there.
        const double back = -moved / 1000.0;
        const auto r = helix::zoffset::adjust(api_, printer_state_, current_z_offset_ + back,
                                              current_z_offset_, back);
        current_z_offset_ = r.new_offset_mm;
        changes.edit([](helix::tune::ChangeLog& log) { log.forget_machine_z(); });
    }
    const int tool = active_offset_tool();
    if (const int moved = changes.log().tool_z_moved(tool); moved != 0) {
        const int active =
            lv_subject_get_int(helix::ToolState::instance().get_active_tool_subject());
        if (helix::zoffset::adjust_tool_offset(api_, printer_state_, active, -moved / 1000.0)) {
            changes.edit([&](helix::tune::ChangeLog& log) { log.forget_tool_z(tool); });
        }
    }
    update_tool_z_displays();
}

void PrintTuneOverlay::handle_z_offset_changed(double delta) {
    const auto r = helix::zoffset::adjust(api_, printer_state_, session_base_z_offset_,
                                          current_z_offset_, delta);
    if (r.clamped_to_noop) {
        return; // already at the session-travel limit
    }
    current_z_offset_ = r.new_offset_mm;
    helix::tune::ChangeTracker::instance().edit([&](helix::tune::ChangeLog& log) {
        log.note_z(static_cast<int>(std::lround(r.applied_delta_mm * 1000.0)));
    });
    update_tool_z_displays();
}

void PrintTuneOverlay::handle_z_step_select(int idx) {
    if (idx < 0 || idx >= static_cast<int>(std::size(helix::zoffset::kZStepAmountsMm))) {
        spdlog::warn("[PrintTuneOverlay] Invalid step index: {}", idx);
        return;
    }
    selected_z_step_idx_ = idx;
    helix::zoffset::set_persisted_step_index(idx);
    lv_subject_set_int(&z_step_selected_subject_, idx);
    lv_subject_set_int(&z_step_microns_subject_, helix::zoffset::step_microns(idx));
    publish_steps();

    spdlog::debug("[PrintTuneOverlay] Z-offset step selected: {}mm",
                  helix::zoffset::kZStepAmountsMm[idx]);
}

void PrintTuneOverlay::handle_z_target_select(int target) {
    if (target != 0 && target != 1) {
        spdlog::warn("[PrintTuneOverlay] Invalid z-offset target: {}", target);
        return;
    }
    // Deliberately NOT persisted, unlike the step amount. The tool target is
    // only meaningful while a specific tool is mounted, and reopening the panel
    // pointed at a tool the user has since swapped away from would aim the
    // buttons somewhere they are not looking.
    lv_subject_set_int(&z_tune_target_subject_, target);
    update_tool_z_displays();
    spdlog::debug("[PrintTuneOverlay] Z-offset target: {}", target == 0 ? "machine" : "tool");
}

void PrintTuneOverlay::update_tool_z_displays() {
    if (!subjects_initialized_) {
        return;
    }
    auto& ts = helix::ToolState::instance();
    const int tool_index = lv_subject_get_int(ts.get_active_tool_subject());
    const bool per_tool =
        lv_subject_get_int(ts.get_per_tool_axis_supported_subject(helix::Axis::Z)) == 1;
    const int offset_tool = ts.offset_tool_for(tool_index);
    const bool tool_known = ts.tool_offset_known(offset_tool, helix::Axis::Z);

    // A per-tool Z offset belongs to a physical toolhead, so the label names
    // the head.
    const std::string tool_display_label = helix::ui::active_head_name_label_for_tool(tool_index);
    std::snprintf(tune_z_tool_label_buf_, sizeof(tune_z_tool_label_buf_), "%s",
                  tool_display_label.c_str());
    lv_subject_set_string(&tune_z_tool_label_subject_, tune_z_tool_label_buf_);

    const int live_microns = static_cast<int>(std::lround(current_z_offset_ * 1000.0));
    const int headline_microns = helix::zoffset::headline_offset_microns(live_microns);
    lv_subject_set_int(&tune_z_offset_microns_subject_, headline_microns);

    char global_mm[16];
    if (helix::zoffset::headline_is_babystep()) {
        // Signed, so a raise reads as "+": the mounted head's own calibrated
        // offset is not part of this number.
        std::snprintf(global_mm, sizeof(global_mm), headline_microns == 0 ? "%.3f mm" : "%+.3f mm",
                      headline_microns / 1000.0);
    } else {
        helix::format::format_distance_mm(current_z_offset_, 3, global_mm, sizeof(global_mm));
    }

    char tool_mm[16] = {};
    if (tool_known) {
        helix::format::format_distance_mm(ts.tool_offset_mm(offset_tool, helix::Axis::Z), 3,
                                          tool_mm, sizeof(tool_mm));
    }

    // The HEADING carries whichever target the buttons drive. Showing the
    // machine-wide value there while the user is adjusting a tool was the whole
    // bug: the tool's own number appeared nowhere on screen, so a press moved a
    // value the panel never displayed.
    const bool on_tool = per_tool && lv_subject_get_int(&z_tune_target_subject_) == 1;
    if (on_tool) {
        // "--" rather than 0.000: nothing has been reported for this tool, and
        // 0 is a legitimate offset we must not fake.
        lv_strlcpy(tune_z_offset_buf_, tool_known ? tool_mm : "--", sizeof(tune_z_offset_buf_));
    } else {
        lv_strlcpy(tune_z_offset_buf_, global_mm, sizeof(tune_z_offset_buf_));
    }
    lv_subject_set_string(&tune_z_offset_subject_, tune_z_offset_buf_);

    // The muted label carries the target the buttons are NOT on, so both
    // numbers are readable at once. Empty on a printer with only one of them.
    if (!per_tool) {
        tune_z_other_buf_[0] = '\0';
    } else if (on_tool) {
        std::snprintf(tune_z_other_buf_, sizeof(tune_z_other_buf_), "%s %s", lv_tr("Global"),
                      global_mm);
    } else if (tool_known) {
        std::snprintf(tune_z_other_buf_, sizeof(tune_z_other_buf_), "%s %s",
                      tool_display_label.c_str(), tool_mm);
    } else {
        tune_z_other_buf_[0] = '\0';
    }
    lv_subject_set_string(&tune_z_other_subject_, tune_z_other_buf_);

    const auto saved = helix::zoffset::saved_offset_line();
    if (saved) {
        lv_strlcpy(tune_z_offset_saved_buf_,
                   helix::zoffset::format_saved_offset_line(*saved).c_str(),
                   sizeof(tune_z_offset_saved_buf_));
        lv_subject_set_string(&tune_z_offset_saved_subject_, tune_z_offset_saved_buf_);
    }
    lv_subject_set_int(&tune_z_offset_saved_visible_subject_, saved ? 1 : 0);
}

void PrintTuneOverlay::handle_z_adjust(int direction) {
    const double amount = helix::zoffset::kZStepAmountsMm[selected_z_step_idx_];
    if (lv_subject_get_int(&z_tune_target_subject_) == 1) {
        handle_tool_z_offset_changed(direction * amount);
        return;
    }
    handle_z_offset_changed(direction * amount);
}

void PrintTuneOverlay::handle_tool_z_offset_changed(double delta) {
    const int tool_index =
        lv_subject_get_int(helix::ToolState::instance().get_active_tool_subject());
    if (!helix::zoffset::adjust_tool_offset(api_, printer_state_, tool_index, delta)) {
        return;
    }
    helix::tune::ChangeTracker::instance().edit([&](helix::tune::ChangeLog& log) {
        log.note_tool_z(helix::ToolState::instance().offset_tool_for(tool_index),
                        static_cast<int>(std::lround(delta * 1000.0)));
    });
    update_tool_z_displays();
}
