// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_calibration_pid.h"

#include "ui_calibration_time.h"
#include "ui_callback_helpers.h"
#include "ui_emergency_stop.h"
#include "ui_error_reporting.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_temperature_utils.h"

#include "ams_state.h"
#include "app_globals.h"
#include "calibration_catalog_inputs.h"
#include "calibration_config_results.h"
#include "calibration_history_store.h"
#include "calibration_run_steps.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/temperature_units.h"
#include "core/timer_guard.h"
#include "filament_database.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klippy_state.h"
#include "locale_formats.h"
#include "observe_language.h"
#include "platform_info.h"
#include "preset_materials.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "setting_rules.h"
#include "temperature_service.h"
#include "thermal_rate_model.h"
#include "tool_fan_names.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <lvgl.h>
#include <memory>
#include <string>
#include <utility>

// STATIC SUBJECT

// State subject (0=IDLE, 1=CALIBRATING, 2=SAVING, 3=COMPLETE, 4=ERROR, 5=MIGRATING, 6=REVIEW)
static helix::Subject s_pid_cal_state;
static bool s_callbacks_registered = false;

// "Taking longer than expected" backstop thresholds (#988). Generous on purpose: a normal
// run completes via the result line well before these, so the reassuring status only shows
// when calibration is genuinely overrunning. Bed allows much longer than extruder because
// slow-cooling beds (e.g. AD5M Pro) legitimately take far longer to cycle.
static constexpr uint32_t kPidOvertimeExtruderMs = 12u * 60u * 1000u; // 12 min
static constexpr uint32_t kPidOvertimeBedMs = 30u * 60u * 1000u;      // 30 min
// MPC_CALIBRATE settles to ambient, heats, then holds at each fan breakpoint.
static constexpr uint32_t kMpcOvertimeExtruderMs = 30u * 60u * 1000u; // 30 min
static constexpr uint32_t kMpcOvertimeBedMs = 60u * 60u * 1000u;      // 60 min

// Non-creating view of the global instance (defined with it at the bottom of
// this file). Returns nullptr when the panel does not currently exist, so
// shutdown callbacks can skip instead of resurrecting it through the getter.
static PIDCalibrationPanel* existing_pid_cal_panel();

// CONSTRUCTOR / DESTRUCTOR

PIDCalibrationPanel::PIDCalibrationPanel() {
    // Zero out buffers
    std::memset(buf_temp_display_, 0, sizeof(buf_temp_display_));
    std::memset(buf_temp_hint_, 0, sizeof(buf_temp_hint_));
    std::memset(buf_calibrating_heater_, 0, sizeof(buf_calibrating_heater_));
    std::memset(buf_pid_kp_, 0, sizeof(buf_pid_kp_));
    std::memset(buf_pid_ki_, 0, sizeof(buf_pid_ki_));
    std::memset(buf_pid_kd_, 0, sizeof(buf_pid_kd_));
    std::memset(buf_error_message_, 0, sizeof(buf_error_message_));
    std::memset(buf_pid_progress_text_, 0, sizeof(buf_pid_progress_text_));
    std::memset(buf_pid_eta_, 0, sizeof(buf_pid_eta_));
    std::memset(buf_mpc_heat_capacity_, 0, sizeof(buf_mpc_heat_capacity_));
    std::memset(buf_mpc_sensor_resp_, 0, sizeof(buf_mpc_sensor_resp_));
    std::memset(buf_mpc_ambient_transfer_, 0, sizeof(buf_mpc_ambient_transfer_));
    std::memset(buf_mpc_fan_transfer_, 0, sizeof(buf_mpc_fan_transfer_));
    std::memset(buf_fan_speed_text_, 0, sizeof(buf_fan_speed_text_));
    std::memset(buf_wattage_display_, 0, sizeof(buf_wattage_display_));
}

PIDCalibrationPanel::~PIDCalibrationPanel() {
    deinit_subjects();

    // stop_progress_tracking() cancels this on the normal path, but a teardown
    // that destroys the panel mid-calibration skips it. StaticPanelRegistry::
    // destroy_all() runs BEFORE lv_deinit(), so a live tick would then fire into
    // a freed `this` (#1173).
    cancel_eta_timer();

    // Clear widget pointers (owned by LVGL)
    overlay_root_ = nullptr;
}

// SUBJECT REGISTRATION

void PIDCalibrationPanel::init_subjects() {
    if (subjects_initialized_) {
        spdlog::debug("[PIDCal] Subjects already initialized");
        return;
    }

    spdlog::debug("[PIDCal] Initializing subjects");

    // Register state subject (shared across all instances)
    UI_MANAGED_SUBJECT_INT(s_pid_cal_state, 0, "pid_cal_state", subjects_);
    result_view_.init_subjects(subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_temp_display_, buf_temp_display_, "", "pid_temp_display",
                              subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_temp_hint_, buf_temp_hint_, "", "pid_temp_hint", subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_calibrating_heater_, buf_calibrating_heater_,
                              "Extruder PID Tuning", "pid_calibrating_heater", subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_pid_kp_, buf_pid_kp_, "0.000", "pid_kp", subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_pid_ki_, buf_pid_ki_, "0.000", "pid_ki", subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_pid_kd_, buf_pid_kd_, "0.000", "pid_kd", subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_result_summary_, buf_result_summary_,
                              "Temperature control has been optimized.", "pid_result_summary",
                              subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_error_message_, buf_error_message_,
                              "An error occurred during calibration.", "pid_error_message",
                              subjects_);

    // Int subject: 1 when extruder selected, 0 when bed selected (controls fan/preset visibility)
    UI_MANAGED_SUBJECT_INT(subj_heater_is_extruder_, 1, "pid_heater_is_extruder", subjects_);
    heads_.init_subjects("pid_cal", subjects_);

    // Int subject: 1 when not idle (disables the primary action)
    UI_MANAGED_SUBJECT_INT(subj_cal_not_idle_, 0, "pid_cal_not_idle", subjects_);

    // Intro, switch page and Advanced
    UI_MANAGED_SUBJECT_INT(subj_page_, 0, "pid_page", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_nozzle_today_, buf_nozzle_today_, "", "pid_nozzle_today",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_bed_today_, buf_bed_today_, "", "pid_bed_today", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_nozzle_note_, buf_nozzle_note_, "", "pid_nozzle_note",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_bed_note_, buf_bed_note_, "", "pid_bed_note", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_nozzle_note_warn_, 0, "pid_nozzle_note_warn", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_bed_note_warn_, 0, "pid_bed_note_warn", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_nozzle_locked_, 0, "pid_nozzle_locked", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_bed_locked_, 0, "pid_bed_locked", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_selected_locked_, 0, "pid_selected_locked", subjects_);
    static constexpr const char* kPresetDegNames[4] = {"pid_preset_deg_0", "pid_preset_deg_1",
                                                       "pid_preset_deg_2", "pid_preset_deg_3"};
    for (size_t i = 0; i < subj_preset_deg_.size(); ++i) {
        UI_MANAGED_SUBJECT_STRING(subj_preset_deg_[i], buf_preset_deg_[i], "", kPresetDegNames[i],
                                  subjects_);
    }
    UI_MANAGED_SUBJECT_INT(subj_preset_sel_, 0, "pid_preset_sel", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_duration_text_, buf_duration_text_, "", "pid_duration_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_heats_to_text_, buf_heats_to_text_, "", "pid_heats_to_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_method_text_, buf_method_text_, "", "pid_method_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_cta_text_, buf_cta_text_, "", "pid_cta_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_restart_note_, buf_restart_note_, "", "pid_restart_note",
                              subjects_);
    UI_MANAGED_SUBJECT_INT(subj_fan_row_shown_, 0, "cal_fan_row_shown", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_fan_locked_, 0, "cal_fan_locked", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_power_known_, 0, "cal_power_known", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_power_pick_, 0, "cal_power_pick", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_switch_ready_, 0, "cal_switch_ready", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_power_source_, buf_power_source_, "", "cal_power_source",
                              subjects_);
    static constexpr const char* kPowerChipNames[4] = {"cal_power_chip_0", "cal_power_chip_1",
                                                       "cal_power_chip_2", "cal_power_chip_3"};
    for (size_t i = 0; i < subj_power_chip_.size(); ++i) {
        UI_MANAGED_SUBJECT_STRING(subj_power_chip_[i], buf_power_chip_[i], "", kPowerChipNames[i],
                                  subjects_);
    }
    // The first item reads "printer.cfg gets control: mpc and the heater power";
    // the config names between these pieces are drawn in the code font.
    UI_MANAGED_SUBJECT_STRING(subj_switch_step_gets_, buf_switch_step_gets_, "",
                              "cal_switch_step_gets", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_switch_step_power_, buf_switch_step_power_, "",
                              "cal_switch_step_power", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_switch_run_text_, buf_switch_run_text_, "",
                              "cal_switch_run_text", subjects_);

    // Progress tracking for calibration
    UI_MANAGED_SUBJECT_INT(subj_pid_progress_, 0, "pid_cal_progress", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_pid_progress_text_, buf_pid_progress_text_, "Starting...",
                              "pid_progress_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_pid_eta_, buf_pid_eta_, "", "pid_cal_eta", subjects_);

    // MPC-related subjects
    UI_MANAGED_SUBJECT_INT(subj_supports_mpc_, 0, "cal_supports_mpc", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_method_is_mpc_, 0, "cal_method_is_mpc", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_show_wattage_, 0, "cal_show_wattage", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_needs_migration_, 0, "cal_needs_migration", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_show_fan_config_, 0, "cal_show_fan_config", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_offer_cooling_fan_, 0, "cal_offer_cooling_fan", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_add_cooling_fan_, 0, "cal_add_cooling_fan", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_fan_is_quick_, 1, "cal_fan_is_quick", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_fan_is_detailed_, 0, "cal_fan_is_detailed", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_fan_is_thorough_, 0, "cal_fan_is_thorough", subjects_);
    UI_MANAGED_SUBJECT_INT(subj_show_pid_fan_, 1, "cal_show_pid_fan", subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_fan_speed_text_, buf_fan_speed_text_, "0%", "cal_fan_speed_text",
                              subjects_);

    UI_MANAGED_SUBJECT_STRING(subj_wattage_display_, buf_wattage_display_, "50 W",
                              "cal_wattage_display", subjects_);

    // MPC result subjects
    UI_MANAGED_SUBJECT_STRING(subj_mpc_heat_capacity_, buf_mpc_heat_capacity_, "",
                              "mpc_block_heat_capacity", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_mpc_sensor_resp_, buf_mpc_sensor_resp_, "",
                              "mpc_sensor_responsiveness", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_mpc_ambient_transfer_, buf_mpc_ambient_transfer_, "",
                              "mpc_ambient_transfer", subjects_);
    UI_MANAGED_SUBJECT_STRING(subj_mpc_fan_transfer_, buf_mpc_fan_transfer_, "",
                              "mpc_fan_ambient_transfer", subjects_);

    subjects_initialized_ = true;

    // Register shutdown cleanup to prevent crashes during lv_deinit().
    // Test the pointer instead of calling get_global_pid_cal_panel(): this
    // callback runs from StaticSubjectRegistry::deinit_all(), which is sequenced
    // AFTER StaticPanelRegistry::destroy_all() has already destroyed the panel.
    // The auto-creating getter would build a replacement whose destructor then
    // runs during static destruction, with LVGL and spdlog already gone.
    StaticSubjectRegistry::instance().register_deinit("PIDCalibrationPanel", []() {
        if (auto* panel = existing_pid_cal_panel()) {
            panel->deinit_subjects();
        }
    });

    if (!s_callbacks_registered) {
        register_xml_callbacks({
            {"on_pid_heater_extruder",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_heater_extruder_clicked(); }},
            {"on_pid_heater_bed",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_heater_bed_clicked(); }},
            {"on_pid_cal_tool",
             [](lv_event_t* e) {
                 get_global_pid_cal_panel().handle_head_clicked(
                     helix::ui::event_user_int(e).value_or(0));
             }},
            {"on_pid_temp_up", [](lv_event_t*) { get_global_pid_cal_panel().handle_temp_up(); }},
            {"on_pid_temp_down",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_temp_down(); }},
            {"on_pid_start",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_start_clicked(); }},
            {"on_pid_abort",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_abort_clicked(); }},
            {"on_pid_done", [](lv_event_t*) { get_global_pid_cal_panel().handle_done_clicked(); }},
            {"on_pid_result_save",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_result_save(); }},
            {"on_pid_result_keep",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_result_keep(); }},
            {"on_pid_result_discard",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_result_discard(); }},
            {"on_pid_retry",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_retry_clicked(); }},
            // Temperature chips: the slot is read from the chip's name.
            {"on_pid_preset_material", on_pid_preset_material},
            {"on_pid_fan_slider_changed", on_fan_slider_changed},
            {"on_pid_back", [](lv_event_t*) { get_global_pid_cal_panel().handle_back_clicked(); }},
            {"on_pid_advanced",
             [](lv_event_t*) { get_global_pid_cal_panel().set_page(Page::ADVANCED); }},
            {"on_pid_advanced_done",
             [](lv_event_t*) { get_global_pid_cal_panel().set_page(Page::INTRO); }},
            {"on_pid_keep_pid",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_keep_pid_clicked(); }},
            {"on_pid_switch_mpc",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_switch_mpc_clicked(); }},
            {"on_cal_measure_fan_row",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_measure_fan_row_clicked(); }},
            {"on_cal_power_pick",
             [](lv_event_t* e) {
                 get_global_pid_cal_panel().handle_power_pick(
                     helix::ui::event_user_int(e).value_or(0));
             }},
            {"on_cal_power_change",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_power_change(); }},
            // MPC method/config callbacks
            {"on_cal_method_pid",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_method_pid_clicked(); }},
            {"on_cal_method_mpc",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_method_mpc_clicked(); }},
            {"on_cal_wattage_up",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_wattage_up(); }},
            {"on_cal_wattage_down",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_wattage_down(); }},
            {"on_cal_fan_quick",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_fan_quick_clicked(); }},
            {"on_cal_fan_detailed",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_fan_detailed_clicked(); }},
            {"on_cal_fan_thorough",
             [](lv_event_t*) { get_global_pid_cal_panel().handle_fan_thorough_clicked(); }},
        });
        s_callbacks_registered = true;
    }

    spdlog::debug("[PIDCal] Subjects and callbacks registered");
}

void PIDCalibrationPanel::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    subjects_.deinit_all();

    subjects_initialized_ = false;
    spdlog::debug("[PIDCal] Subjects deinitialized");
}

// CREATE / SETUP

lv_obj_t* PIDCalibrationPanel::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }
    setup_widgets();
    return overlay_root_;
}

void PIDCalibrationPanel::setup_widgets() {
    if (!overlay_root_) {
        spdlog::error("[PIDCal] NULL overlay_root_");
        return;
    }

    fan_slider_ = helix::ui::find_required(overlay_root_, "fan_speed_slider", get_name());

    // Event callbacks are registered via XML <event_cb> elements
    // State visibility is controlled via subject binding in XML

    set_state(State::IDLE);
    update_temp_display();
    update_temp_hint();

    spdlog::debug("[PIDCal] Widget setup complete");
}

// LIFECYCLE HOOKS

void PIDCalibrationPanel::on_activate() {
    // Call base class first
    OverlayBase::on_activate();

    spdlog::debug("[PIDCal] on_activate()");

    // A run still in flight owns this panel's state, and a wake from the
    // screensaver resumes what the panel showed: a result that landed behind
    // the screensaver stays on screen. Resetting under a live calibration
    // would also make on_mpc_result() discard its result, since it only
    // accepts one while the state says CALIBRATING.
    const bool waking = take_wake();
    if ((waking && state_ != State::IDLE) || state_ == State::CALIBRATING ||
        state_ == State::MIGRATING) {
        spdlog::info("[PIDCal] Reactivated (wake={}) - keeping state {}", waking,
                     static_cast<int>(state_));
        // on_deactivating() stopped following the heater; the run did not stop.
        if (state_ == State::CALIBRATING) {
            setup_pid_graph();
            // A run that began behind the screensaver (a migration finishing)
            // has no tracker yet; one that was suspended keeps what it measured.
            if (std::exchange(tracking_starts_on_wake_, false)) {
                start_progress_tracking();
            } else {
                attach_progress_tracking();
            }
        }
        return;
    }

    // Reset to idle state with default values
    set_state(State::IDLE);
    selected_heater_ = Heater::EXTRUDER;
    heads_.select_active();
    auto& tools = helix::ToolState::instance();
    active_tool_observer_ = helix::ui::observe<int>(
        tools.get_active_tool_subject(), this,
        [](PIDCalibrationPanel* self, int) { self->on_active_tool_changed(); },
        tools.get_subjects_lifetime());
    auto& history = helix::calibration::CalibrationHistory::instance();
    if (lv_subject_t* version = history.version_subject()) {
        history_observer_ = helix::ui::observe<int>(
            version, this, [](PIDCalibrationPanel* self, int) { self->update_heater_cards(); },
            history.version_lifetime());
    }
    language_observer_ = helix::ui::observe_language_change(
        this, [](PIDCalibrationPanel* self) { self->refresh_translated_text(); });
    fan_speed_ = 0;
    has_old_values_ = false;
    update_fan_slider(0);
    lv_subject_set_int(&subj_heater_is_extruder_, 1);
    set_page(Page::INTRO);
    refresh_preset_temps();
    select_preset(0);

    // Reset MPC state
    selected_method_ = CalibMethod::PID;
    lv_subject_set_int(&subj_method_is_mpc_, 0);
    lv_subject_set_int(&subj_show_wattage_, 0);
    lv_subject_set_int(&subj_needs_migration_, 0);
    lv_subject_set_int(&subj_supports_mpc_, 0);
    fan_breakpoints_ = kFanBpQuick;
    lv_subject_set_int(&subj_fan_is_quick_, 1);
    lv_subject_set_int(&subj_fan_is_detailed_, 0);
    lv_subject_set_int(&subj_fan_is_thorough_, 0);
    heater_wattage_ = kWattageDefaultExtruder;
    update_wattage_display();
    needs_migration_ = false;
    supports_mpc_ = false;
    current_control_ = ControlType::UNKNOWN;
    heater_names_cooling_fan_ = true;
    heater_control_ = {ControlType::UNKNOWN, ControlType::UNKNOWN};
    heater_control_name_ = {};
    lv_subject_set_int(&subj_add_cooling_fan_, 1);
    lv_subject_set_int(&subj_power_known_, 0);
    lv_subject_set_int(&subj_power_pick_, 0);
    lv_subject_set_int(&subj_switch_ready_, 0);
    lv_subject_set_string(&subj_power_source_, "");

    update_fan_section_visibility();

    // Fetch current PID values now (while no gcode traffic) for delta display later
    fetch_old_pid_values();

    // Discovery's capability answer is the primary source; the control-type query refines it
    if (get_printer_state().get_capability_overrides().supports_mpc_calibration()) {
        supports_mpc_ = true;
        lv_subject_set_int(&subj_supports_mpc_, 1);
    }

    // Detect heater control type (only relevant where MPC is supported)
    if (api_ && supports_mpc_) {
        detect_heater_control_type();
    }
    refresh_heater_controls();
    refresh_translated_text();

    // Demo mode: inject results after on_activate() finishes its reset
    if (demo_inject_pending_) {
        demo_inject_pending_ = false;
        inject_demo_results();
    }
}

void PIDCalibrationPanel::on_deactivating(DeactivateReason reason) {
    spdlog::debug("[PIDCal] on_deactivating({})", deactivate_reason_name(reason));

    stop_progress_tracking();

    // Teardown graph before deactivating
    teardown_pid_graph();

    // An idle screen is not a walk-away: this panel stays on the stack and is
    // reactivated on the next touch, so the run keeps its fan curve and its
    // heaters and goes on reporting here. A calibration runs for minutes with
    // nobody touching the screen, which is exactly when the screensaver fires.
    if (reason == DeactivateReason::Suspended) {
        return;
    }
    run_lifetime_.invalidate();
    cancel_klippy_ready_wait();

    // Klipper runs one command at a time, so a running print owns the fan and
    // heaters. A paused one accepts commands: a calibration started then set the
    // fan, and turns its own heater off.
    const PrintState lifecycle = get_printer_state().print_state().get_print_lifecycle();
    if (job_holds_machine(lifecycle)) {
        if (state_ == State::CALIBRATING)
            spdlog::info("[PIDCal] Leaving calibration during a print: heaters left on");
        if (lifecycle == PrintState::Paused)
            turn_off_fan();
        else
            fan_sent_ = false;
        return;
    }

    // Turn off fan if it was running
    turn_off_fan();

    // If calibration is in progress, abort it
    if (state_ == State::CALIBRATING) {
        spdlog::info("[PIDCal] Aborting calibration on deactivate");
        EmergencyStopOverlay::instance().suppress_recovery_dialog(
            helix::recovery_suppression::LONG);
        if (api_) {
            api_->execute_gcode("TURN_OFF_HEATERS", nullptr, nullptr);
        }
        // The run is over; coming back shows the panel ready for another.
        set_state(State::IDLE);
    }
}

void PIDCalibrationPanel::cleanup() {
    spdlog::debug("[PIDCal] Cleaning up");
    holds_.release();
    run_lifetime_.invalidate();
    cancel_klippy_ready_wait();
    active_tool_observer_.reset();
    history_observer_.reset();
    language_observer_.reset();

    // Stop progress tracking before cleanup
    stop_progress_tracking();

    // Teardown graph before cleanup
    teardown_pid_graph();

    // Unregister from NavigationManager before cleaning up
    if (overlay_root_) {
        helix::nav::unregister_overlay(overlay_root_);
    }

    fan_slider_ = nullptr;

    OverlayBase::cleanup();

    // Clear references
}

void PIDCalibrationPanel::on_ui_destroyed() {
    // The tree is gone: the graph, the slider and anything ticking against them go
    // with it. on_deactivating() already stopped these on a normal pop.
    stop_progress_tracking();
    teardown_pid_graph();
    fan_slider_ = nullptr;
}

// FAN CONTROL

void PIDCalibrationPanel::turn_off_fan() {
    if (!fan_sent_) {
        return;
    }
    fan_sent_ = false;
    if (api_) {
        api_->execute_gcode("M107", nullptr, nullptr);
        spdlog::debug("[PIDCal] Fan turned off after calibration");
    }
}

// STATE MANAGEMENT

helix::calibration::StageNeeds PIDCalibrationPanel::stage_needs(State state) {
    return {/*machine_busy=*/state == State::CALIBRATING, /*hands_on=*/false};
}

void PIDCalibrationPanel::set_state(State new_state) {
    spdlog::debug("[PIDCal] State change: {} -> {}", static_cast<int>(state_),
                  static_cast<int>(new_state));

    // Teardown graph when leaving CALIBRATING state
    if (state_ == State::CALIBRATING && new_state != State::CALIBRATING) {
        teardown_pid_graph();
    }

    state_ = new_state;
    holds_.apply(stage_needs(new_state));

    // Update subjects - XML bindings handle visibility automatically
    // State mapping: 0=IDLE, 1=CALIBRATING, 2=SAVING, 3=COMPLETE, 4=ERROR, 5=MIGRATING, 6=REVIEW
    lv_subject_set_int(&s_pid_cal_state, static_cast<int>(new_state));
    // Disable Start button in header when not idle
    lv_subject_set_int(&subj_cal_not_idle_, new_state != State::IDLE ? 1 : 0);

    // Setup graph and progress tracking when entering CALIBRATING state
    if (new_state == State::CALIBRATING) {
        // Behind the screensaver nothing is drawn; the wake sets these up.
        if (!suspended())
            setup_pid_graph();
        // Reset progress
        cal_start_tick_ms_ = lv_tick_get();
        pid_estimated_total_ = 3;
        has_sample_progress_ = false;
        lv_subject_set_int(&subj_pid_progress_, 0);
        lv_subject_set_string(&subj_pid_progress_text_, lv_tr("Starting..."));
        lv_subject_set_string(&subj_pid_eta_, "");
        tracking_starts_on_wake_ = suspended();
        if (!suspended())
            start_progress_tracking();
    } else {
        cal_start_tick_ms_ = 0;
        stop_progress_tracking();
    }
}

// UI UPDATES

void PIDCalibrationPanel::update_fan_slider(int speed) {
    if (fan_slider_)
        lv_slider_set_value(fan_slider_, speed, LV_ANIM_OFF);
    char buf[8];
    snprintf(buf, sizeof(buf), "%d%%", speed);
    lv_subject_set_string(&subj_fan_speed_text_, buf);
}

void PIDCalibrationPanel::format_pid_value(char* buf, size_t buf_size, float new_val,
                                           float old_val) {
    if (has_old_values_ && old_val > 0.001f) {
        float pct = ((new_val - old_val) / old_val) * 100.0f;
        snprintf(buf, buf_size, "%.3f (%+.0f%%)", new_val, pct);
    } else {
        snprintf(buf, buf_size, "%.3f", new_val);
    }
}

void PIDCalibrationPanel::update_wattage_display() {
    char buf[16];
    snprintf(buf, sizeof(buf), "%d W", heater_wattage_);
    lv_subject_set_string(&subj_wattage_display_, buf);
}

std::string PIDCalibrationPanel::extruder_name() const {
    if (const auto head = heads_.selected_head(); head && head->extruder_name) {
        return *head->extruder_name;
    }
    return get_printer_state().temperature_state().active_extruder_name();
}

std::string PIDCalibrationPanel::heater_name() const {
    if (selected_heater_ == Heater::BED) {
        return "heater_bed";
    }
    return nozzle_heater_name();
}

std::string PIDCalibrationPanel::nozzle_heater_name() const {
    if (const auto head = heads_.selected_head()) {
        auto& tools = helix::ToolState::instance().tools();
        const int tool =
            head->representative_tool(helix::ToolState::instance().active_tool_index());
        if (tool >= 0 && tool < static_cast<int>(tools.size())) {
            return tools[static_cast<size_t>(tool)].effective_heater();
        }
    }
    return get_printer_state().temperature_state().active_extruder_name();
}

bool PIDCalibrationPanel::part_fan_reaches_heater() const {
    return selected_heater_ == Heater::EXTRUDER && heads_.selected_holds_active_tool();
}

std::string PIDCalibrationPanel::mpc_cooling_fan() const {
    if (!part_fan_reaches_heater()) {
        return "";
    }
    const auto& tool_state = helix::ToolState::instance();
    const auto& tools = tool_state.tools();
    const int tool = tool_state.active_tool_index();
    if (tool < 0 || tool >= static_cast<int>(tools.size())) {
        return "";
    }
    // T0 is named "fan" whether or not the printer has a [fan], and Kalico
    // refuses to start when cooling_fan names an object it cannot find.
    const std::string fan = tools[static_cast<size_t>(tool)].fan_name.value_or("");
    if (fan.empty() || !api_) {
        return "";
    }
    return helix::tool_fans::object_for(fan, api_->hardware().fans());
}

void PIDCalibrationPanel::update_fan_section_visibility() {
    bool is_extruder = (selected_heater_ == Heater::EXTRUDER);
    bool is_mpc = (selected_method_ == CalibMethod::MPC);
    lv_subject_set_int(&subj_show_pid_fan_, (part_fan_reaches_heater() && !is_mpc) ? 1 : 0);
    lv_subject_set_int(&subj_show_fan_config_, (is_extruder && is_mpc) ? 1 : 0);

    const std::string part_fan = mpc_cooling_fan();
    // Adding cooling_fan rewrites the heater's config section, which supervising
    // firmware owns (#2154).
    const bool offer =
        !helix::firmware_supervised() &&
        offers_cooling_fan(current_control_, selected_method_, heater_names_cooling_fan_, part_fan);
    lv_subject_set_int(&subj_offer_cooling_fan_, offer ? 1 : 0);

    // An MPC heater that already names its fan always measures it.
    const bool locked =
        is_extruder && is_mpc && current_control_ == ControlType::MPC && heater_names_cooling_fan_;
    const bool shown = is_extruder && is_mpc && (locked || !part_fan.empty());
    lv_subject_set_int(&subj_fan_locked_, locked ? 1 : 0);
    lv_subject_set_int(&subj_fan_row_shown_, shown ? 1 : 0);
    spdlog::debug("[PIDCal] Part fan '{}' (reaches heater: {}), switch shown={} locked={}",
                  part_fan, part_fan_reaches_heater(), shown, locked);
    if (locked) {
        lv_subject_set_int(&subj_add_cooling_fan_, 1);
    } else if (!shown) {
        lv_subject_set_int(&subj_add_cooling_fan_, 0);
    }
}

bool PIDCalibrationPanel::fan_declined() const {
    return lv_subject_get_int(subj_fan_row_shown_.get()) == 1 &&
           lv_subject_get_int(subj_add_cooling_fan_.get()) == 0;
}

bool PIDCalibrationPanel::adding_cooling_fan() {
    return lv_subject_get_int(&subj_offer_cooling_fan_) == 1 &&
           lv_subject_get_int(&subj_add_cooling_fan_) == 1;
}

void PIDCalibrationPanel::update_temp_display() {
    lv_subject_set_string(&subj_temp_display_,
                          helix::units::format_display_temp(target_temp_).c_str());
}

void PIDCalibrationPanel::update_temp_hint() {
    // The hint describes the material, not the slot: its recommended nozzle
    // window, which a branded product does not carry, and its bed temperature.
    if (!selected_material_.empty()) {
        auto mat = filament::find_material(selected_material_);
        if (mat) {
            char hint[64];
            if (selected_heater_ == Heater::EXTRUDER) {
                char range[24];
                helix::ui::temperature::format_temperature_range(mat->nozzle_min, mat->nozzle_max,
                                                                 range, sizeof(range));
                snprintf(hint, sizeof(hint), "%s: %s range", selected_material_.c_str(), range);
            } else {
                snprintf(hint, sizeof(hint), "%s: bed temp %s", selected_material_.c_str(),
                         helix::units::format_display_temp(mat->bed_temp).c_str());
            }
            lv_subject_set_string(&subj_temp_hint_, hint);
            return;
        }
    }
    lv_subject_set_string(&subj_temp_hint_, "Select a material or adjust temperature");
}

// TEMPERATURE GRAPH

void PIDCalibrationPanel::set_temp_control_panel(TemperatureService* tcp) {
    temp_control_panel_ = tcp;
    spdlog::trace("[{}] TemperatureService set", get_name());
}

void PIDCalibrationPanel::setup_pid_graph() {
    if (pid_graph_ || !overlay_root_)
        return; // Already set up, or no tree to draw into

    lv_obj_t* container =
        helix::ui::find_required(overlay_root_, "pid_temp_graph_container", get_name());
    if (!container) {
        spdlog::warn("[{}] pid_temp_graph_container not found", get_name());
        return;
    }

    pid_graph_ = ui_temp_graph_create(container);
    if (!pid_graph_) {
        spdlog::error("[{}] Failed to create PID temp graph", get_name());
        return;
    }

    // Size chart to fill container
    lv_obj_t* chart = ui_temp_graph_get_chart(pid_graph_);
    lv_obj_set_size(chart, lv_pct(100), lv_pct(100));

    // Configure for PID calibration view
    bool is_extruder = (selected_heater_ == Heater::EXTRUDER);
    float max_temp = is_extruder ? 300.0f : 150.0f;
    ui_temp_graph_set_temp_range(pid_graph_, 0.0f, max_temp);
    ui_temp_graph_set_point_count(pid_graph_, 300); // 5 min at 1Hz
    ui_temp_graph_set_y_axis(pid_graph_, is_extruder ? 100.0f : 50.0f, true);
    ui_temp_graph_set_axis_size(pid_graph_, "xs");

    const char* series_name = is_extruder ? "Nozzle" : "Bed";
    lv_color_t color = is_extruder ? lv_color_hex(0xFF4444) : lv_color_hex(0x00CED1);
    pid_graph_series_id_ = ui_temp_graph_add_series(pid_graph_, series_name, color);

    if (pid_graph_series_id_ != SeriesId::None) {
        // Show target temperature line
        ui_temp_graph_set_series_target(pid_graph_, pid_graph_series_id_,
                                        static_cast<float>(target_temp_), true);

        // Register with TemperatureService for live updates
        if (temp_control_panel_) {
            temp_control_panel_->register_heater_graph(pid_graph_, pid_graph_series_id_,
                                                       run_heater_);
        }
    }

    spdlog::debug("[{}] PID temp graph created for {}", get_name(), run_heater_);
}

void PIDCalibrationPanel::teardown_pid_graph() {
    if (!pid_graph_)
        return;

    // Unregister from TemperatureService first
    if (temp_control_panel_) {
        temp_control_panel_->unregister_heater_graph(pid_graph_);
    }

    ui_temp_graph_destroy(pid_graph_);
    pid_graph_ = nullptr;
    pid_graph_series_id_ = SeriesId::None;

    spdlog::debug("[{}] PID temp graph destroyed", get_name());
}

// GCODE COMMANDS

void PIDCalibrationPanel::send_pid_calibrate() {
    if (!api_) {
        spdlog::error("[PIDCal] No IMoonrakerAPI");
        on_calibration_result(false, 0, 0, 0, "No printer connection");
        return;
    }

    const std::string& heater = run_heater_;

    // Set fan speed before calibration (extruder only)
    if (selected_heater_ == Heater::EXTRUDER && fan_speed_ > 0 && part_fan_reaches_heater() &&
        api_) {
        char fan_cmd[32];
        snprintf(fan_cmd, sizeof(fan_cmd), "M106 S%d", fan_speed_ * 255 / 100);
        spdlog::info("[PIDCal] Setting fan: {}", fan_cmd);
        api_->execute_gcode(fan_cmd, nullptr, nullptr);
        fan_sent_ = true;
    }

    const char* label = (selected_heater_ == Heater::EXTRUDER) ? lv_tr("Extruder PID Tuning")
                                                               : lv_tr("Heated Bed PID Tuning");
    lv_subject_set_string(&subj_calibrating_heater_, label);

    spdlog::info("[PIDCal] Starting PID calibration: {} at {}°C", heater, target_temp_);

    auto token = run_lifetime_.token();
    const uint32_t run = run_generation_;
    api_->advanced().start_pid_calibrate(
        heater, target_temp_,
        [this, token, run](float kp, float ki, float kd) {
            // Callback from background thread - marshal to UI thread
            token.defer([this, run, kp, ki, kd]() {
                // Ignore results if user already aborted
                if (state_ != State::CALIBRATING || run != run_generation_) {
                    spdlog::info("[PIDCal] Ignoring PID result (state={}, user likely aborted)",
                                 static_cast<int>(state_));
                    return;
                }
                turn_off_fan();
                on_calibration_result(true, kp, ki, kd);
            });
        },
        [this, token, run](const MoonrakerError& err) {
            std::string msg = err.message;
            token.defer([this, run, msg]() {
                if (state_ != State::CALIBRATING || run != run_generation_) {
                    spdlog::info("[PIDCal] Ignoring PID error (state={}, user likely aborted)",
                                 static_cast<int>(state_));
                    return;
                }
                turn_off_fan();
                on_calibration_result(false, 0, 0, 0, msg);
            });
        },
        [this, token, run](int sample, float tolerance) {
            token.defer([this, run, sample, tolerance]() {
                if (run == run_generation_)
                    on_pid_progress(sample, tolerance);
            });
        });
}

void PIDCalibrationPanel::send_save_config() {
    if (!api_)
        return;

    spdlog::info("[PIDCal] Sending SAVE_CONFIG");

    // SAVE_CONFIG's reply is dropped by the restart it triggers, so the watch
    // decides the outcome from Klipper coming back rather than from the rpc.
    // Without it every successful save logged a "Save config failed" warning
    // (prestonbrown/helixscreen#1359).
    save_watch_.begin(
        api_, "Saving config... Klipper will restart.",
        [this]() {
            if (state_ == State::SAVING) {
                record_kept_result();
                set_state(State::COMPLETE);
            }
        },
        [this](const std::string& msg) {
            // Still show results even if the save genuinely failed: the tuned
            // values are worth seeing whether or not they reached printer.cfg.
            spdlog::warn("[PIDCal] Save config failed: {}", msg);
            if (state_ == State::SAVING) {
                set_state(State::COMPLETE);
            }
        });
}

namespace {

/// What a heater's stored result reads as: "Nozzle Kp 22.9 ..." or "Bed MPC".
std::string heater_summary(const std::string& heater, const nlohmann::json& body) {
    const std::string label = heater == "heater_bed" ? lv_tr("Bed") : lv_tr("Nozzle");
    if (helix::json_util::safe_string(body, "control", "pid") == "mpc") {
        return fmt::format("{} MPC", label);
    }
    if (!body.contains("kp")) {
        return label;
    }
    return fmt::format("{} {}", label,
                       helix::calibration::format_pid(helix::json_util::safe_double(body, "kp"),
                                                      helix::json_util::safe_double(body, "ki"),
                                                      helix::json_util::safe_double(body, "kd")));
}

} // namespace

void PIDCalibrationPanel::record_kept_result() {
    if (!api_ || run_heater_.empty()) {
        return;
    }
    // The heaters tune one at a time: each keeps what the other recorded, with its own date.
    auto& history = helix::calibration::CalibrationHistory::instance();
    nlohmann::json values = nlohmann::json::object();
    if (const auto* last = history.entry("heaters")) {
        values = last->values;
        // A record from before heaters kept their own dates (the guided run's, or an older
        // save) carries one date for all of them: it is each heater's until replaced.
        for (auto& [name, body] : values.items()) {
            if (!body.is_object()) {
                continue;
            }
            if (!body.contains("date")) {
                body["date"] = last->date;
            }
            if (!body.contains("summary")) {
                body["summary"] = heater_summary(name, body);
            }
        }
    }
    const bool mpc = selected_method_ == CalibMethod::MPC;
    nlohmann::json heater = {{"control", mpc ? "mpc" : "pid"},
                             {"date", helix::calibration::iso_date(std::time(nullptr))}};
    if (!mpc) {
        heater["kp"] = result_kp_;
        heater["ki"] = result_ki_;
        heater["kd"] = result_kd_;
    }
    heater["summary"] = heater_summary(run_heater_, heater);
    values[run_heater_] = std::move(heater);

    std::string joined;
    for (const auto& [name, body] : values.items()) {
        if (body.is_object() && body.contains("summary")) {
            joined += (joined.empty() ? "" : ", ") + helix::json_util::safe_string(body, "summary");
        }
    }
    history.record(*api_, "heaters", joined, values);
}

void PIDCalibrationPanel::fetch_old_pid_values() {
    has_old_values_ = false;
    if (!api_) {
        spdlog::debug("[PIDCal] fetch_old_pid_values: no API, bailing");
        return;
    }

    const std::string heater = heater_name();
    spdlog::debug("[PIDCal] Fetching old PID values for '{}'", heater);

    auto token = lifetime_.token();
    api_->advanced().get_heater_pid_values(
        heater,
        [this, token](float kp, float ki, float kd) {
            token.defer([this, kp, ki, kd]() {
                old_kp_ = kp;
                old_ki_ = ki;
                old_kd_ = kd;
                has_old_values_ = true;
                spdlog::debug("[PIDCal] Got old PID values: Kp={:.3f} Ki={:.3f} Kd={:.3f}", kp, ki,
                              kd);
            });
        },
        [heater](const MoonrakerError& err) {
            spdlog::warn("[PIDCal] Failed to fetch old PID for '{}': {}", heater, err.message);
        });
}

// EVENT HANDLERS

void PIDCalibrationPanel::handle_heater_extruder_clicked() {
    if (state_ != State::IDLE)
        return;

    spdlog::debug("[PIDCal] Extruder selected");
    selected_heater_ = Heater::EXTRUDER;
    lv_subject_set_int(&subj_heater_is_extruder_, 1);
    refresh_preset_temps();
    select_preset(0);
    update_fan_section_visibility();
    fetch_old_pid_values();

    // Update MPC defaults for extruder
    if (supports_mpc_) {
        heater_wattage_ = kWattageDefaultExtruder;
        update_wattage_display();
        // The new heater's control type is unread until the query answers
        current_control_ = ControlType::UNKNOWN;
        update_migration_notice();
        detect_heater_control_type();
    }
    update_heater_cards();
    update_badges();
    update_cta();
}

void PIDCalibrationPanel::on_active_tool_changed() {
    if (state_ != State::IDLE) {
        return;
    }
    heads_.refresh();
    if (!part_fan_reaches_heater()) {
        fan_speed_ = 0;
        update_fan_slider(0);
    }
    update_fan_section_visibility();
    update_heater_cards();
}

void PIDCalibrationPanel::handle_head_clicked(int head) {
    if (state_ != State::IDLE || selected_heater_ != Heater::EXTRUDER)
        return;

    heads_.select(head);
    spdlog::debug("[PIDCal] Head {} selected ({})", heads_.selected(), heater_name());
    if (!part_fan_reaches_heater()) {
        fan_speed_ = 0;
        update_fan_slider(0);
    }
    update_fan_section_visibility();
    fetch_old_pid_values();
    update_heater_cards();

    if (supports_mpc_) {
        // The new heater's control type is unread until the query answers
        current_control_ = ControlType::UNKNOWN;
        update_migration_notice();
        detect_heater_control_type();
    }
}

void PIDCalibrationPanel::handle_heater_bed_clicked() {
    if (state_ != State::IDLE)
        return;

    spdlog::debug("[PIDCal] Heated bed selected");
    selected_heater_ = Heater::BED;
    fan_speed_ = 0;
    update_fan_slider(0);
    lv_subject_set_int(&subj_heater_is_extruder_, 0);
    refresh_preset_temps();
    select_preset(0);
    update_fan_section_visibility();
    fetch_old_pid_values();

    // Update MPC defaults for bed (higher wattage, no fan config)
    if (supports_mpc_) {
        heater_wattage_ = kWattageDefaultBed;
        update_wattage_display();
        // The new heater's control type is unread until the query answers
        current_control_ = ControlType::UNKNOWN;
        update_migration_notice();
        detect_heater_control_type();
    }
    update_heater_cards();
    update_badges();
    update_cta();
}

void PIDCalibrationPanel::handle_temp_up() {
    if (state_ != State::IDLE)
        return;

    int max_temp = (selected_heater_ == Heater::EXTRUDER) ? kExtruderMaxTemp : kBedMaxTemp;

    if (target_temp_ < max_temp) {
        target_temp_ += 5;
        selected_material_.clear();
        lv_subject_set_int(&subj_preset_sel_, -1);
        update_temp_display();
        update_temp_hint();
        update_badges();
    }
}

void PIDCalibrationPanel::handle_temp_down() {
    if (state_ != State::IDLE)
        return;

    int min_temp = (selected_heater_ == Heater::EXTRUDER) ? kExtruderMinTemp : kBedMinTemp;

    if (target_temp_ > min_temp) {
        target_temp_ -= 5;
        selected_material_.clear();
        lv_subject_set_int(&subj_preset_sel_, -1);
        update_temp_display();
        update_temp_hint();
        update_badges();
    }
}

void PIDCalibrationPanel::handle_start_clicked() {
    spdlog::debug("[PIDCal] Start clicked (method={})",
                  selected_method_ == CalibMethod::MPC ? "MPC" : "PID");
    run_switched_control_ = false;
    if (heater_locked(selected_heater_) || nozzle_heat_refused()) {
        return;
    }
    // The nozzle's move to MPC has its own confirm page; the rarer rewrites
    // (back to PID, a bed to MPC, naming the part fan) confirm in a dialog.
    if (needs_migration_ && selected_method_ == CalibMethod::MPC &&
        selected_heater_ == Heater::EXTRUDER) {
        show_switch_page();
        return;
    }
    if (needs_migration_ || adding_cooling_fan()) {
        confirm_migration();
        return;
    }

    begin_calibration(selected_method_);
}

bool PIDCalibrationPanel::nozzle_heat_refused() const {
    if (selected_heater_ != Heater::EXTRUDER) {
        return false;
    }
    // PID_CALIBRATE / MPC_CALIBRATE heat by name, past any printer-side M104
    // guard, so the filament system's refusal is checked before each start.
    const std::string blocked = helix::AmsState::instance().nozzle_heat_blocked_reason();
    if (blocked.empty()) {
        return false;
    }
    NOTIFY_WARNING("{}", blocked);
    return true;
}

void PIDCalibrationPanel::begin_calibration(CalibMethod method) {
    ++run_generation_;
    run_heater_ = heater_name();
    run_extruder_ = extruder_name();
    set_state(State::CALIBRATING);
    if (method == CalibMethod::MPC) {
        send_mpc_calibrate();
    } else {
        send_pid_calibrate();
    }
}

void PIDCalibrationPanel::begin_calibration_when_ready(CalibMethod method) {
    cancel_klippy_ready_wait();
    lv_subject_t* klippy =
        api_ ? api_->printer_state().network_state().get_klippy_state_subject() : nullptr;
    if (!klippy || lv_subject_get_int(klippy) == static_cast<int>(helix::KlippyState::READY)) {
        begin_calibration(method);
        return;
    }

    // The state the restart left behind (notify_klippy_disconnected sets
    // SHUTDOWN) is what this waits out. A shutdown or error reported after
    // that is a new one (an e-stop, an MCU fault): heating after it needs a
    // fresh start.
    const int left_by_restart = lv_subject_get_int(klippy);
    klippy_ready_moved_ = false;
    spdlog::info("[PIDCal] Waiting for the client to see Klipper ready before calibrating");
    klippy_ready_observer_ = helix::ui::observe<int>(
        klippy, this,
        [method, left_by_restart](PIDCalibrationPanel* self, int state) {
            if (self->state_ != State::MIGRATING) {
                self->cancel_klippy_ready_wait();
                return;
            }
            if (!self->klippy_ready_moved_ && state == left_by_restart) {
                return;
            }
            self->klippy_ready_moved_ = true;
            switch (static_cast<helix::KlippyState>(state)) {
            case helix::KlippyState::READY:
                self->cancel_klippy_ready_wait();
                spdlog::info("[PIDCal] Client sees Klipper ready, starting calibration");
                self->begin_calibration(method);
                return;
            case helix::KlippyState::STARTUP:
                return;
            default:
                self->fail_klippy_ready_wait("Klipper stopped again after the restart");
                return;
            }
        },
        api_->printer_state().get_subjects_lifetime());

    klippy_ready_wait_.begin(static_cast<uint32_t>(migration_restart_timeout_ms_), [this]() {
        fail_klippy_ready_wait("the connection never reported Klipper ready");
    });
}

void PIDCalibrationPanel::fail_klippy_ready_wait(const char* why) {
    cancel_klippy_ready_wait();
    if (state_ != State::MIGRATING) {
        return;
    }
    spdlog::error("[PIDCal] Not calibrating after the migration: {}", why);
    lv_subject_set_string(&subj_error_message_,
                          "Klipper restarted on the new settings, but did not report "
                          "ready. Start the calibration again.");
    set_state(State::ERROR);
}

void PIDCalibrationPanel::cancel_klippy_ready_wait() {
    klippy_ready_observer_.reset();
    klippy_ready_wait_.end();
}

void PIDCalibrationPanel::confirm_migration() {
    const bool to_mpc = selected_method_ == CalibMethod::MPC;

    // Start looks like the dangerous button, but Cancel is the one that bites:
    // aborting a running calibration is M112 plus a firmware restart. Confirm
    // before the config is touched, so declining costs nothing.
    const bool adding_fan = adding_cooling_fan();
    const char* what =
        adding_fan
            ? lv_tr("Naming the part fan lets MPC account for its cooling. Klipper restarts, then "
                    "this heater is calibrated. That takes several minutes at temperature.")
        : to_mpc ? lv_tr("Switching to MPC changes how this heater is controlled, then calibrates "
                         "it. That takes several minutes at temperature.")
                 : lv_tr("Switching back to PID changes how this heater is controlled, then "
                         "calibrates it. That takes several minutes at temperature.");

    helix::ui::ConfirmOptions opts;
    opts.owner_token = lifetime_.token();

    helix::ui::confirm_config_rewrite(
        adding_fan ? lv_tr("Add part fan to MPC?") : lv_tr("Change heater control?"), what,
        lv_tr("Continue"),
        [this, adding_fan]() {
            if (!migration_still_valid(adding_fan, adding_cooling_fan(), needs_migration_)) {
                spdlog::warn("[PIDCal] Config rewrite no longer applies; nothing changed");
                return;
            }
            if (nozzle_heat_refused()) {
                return;
            }
            set_state(State::MIGRATING);
            start_migration(selected_method_, adding_fan);
        },
        opts);
}

void PIDCalibrationPanel::handle_abort_clicked() {
    spdlog::info("[PIDCal] Abort clicked, sending emergency stop + firmware restart");
    ++run_generation_;
    cancel_klippy_ready_wait();

    // E-stop + firmware restart: klippy comes back, so this is an expected
    // reconnect, not a fault
    helix::ui::begin_expected_klippy_restart("Firmware restarting...", api_);

    // M112 emergency stop halts immediately at MCU level (bypasses blocked gcode queue),
    // then firmware restart brings Klipper back online
    if (api_) {
        api_->emergency_stop(
            [this]() {
                spdlog::debug("[PIDCal] Emergency stop sent, sending firmware restart");
                if (api_) {
                    api_->restart_firmware(
                        []() { spdlog::debug("[PIDCal] Firmware restart initiated"); },
                        [](const MoonrakerError& err) {
                            spdlog::warn("[PIDCal] Firmware restart failed: {}", err.message);
                        });
                }
            },
            [](const MoonrakerError& err) {
                spdlog::warn("[PIDCal] Emergency stop failed: {}", err.message);
            });
    }

    set_state(State::IDLE);
}

void PIDCalibrationPanel::handle_preset_clicked(int temp, const char* material_name) {
    if (state_ != State::IDLE)
        return;

    spdlog::debug("[PIDCal] Preset: {} at {}°C", material_name, temp);
    target_temp_ = temp;
    selected_material_ = material_name;
    update_temp_display();
    update_temp_hint();
    update_badges();
}

void PIDCalibrationPanel::handle_done_clicked() {
    spdlog::debug("[PIDCal] Done clicked");
    set_state(State::IDLE);
    helix::nav::go_back();
}

void PIDCalibrationPanel::show_review(std::vector<helix::calibration::ResultRow> rows) {
    const std::string title = selected_heater_ == Heater::EXTRUDER ? lv_tr("Nozzle heater tuned")
                                                                   : lv_tr("Bed heater tuned");
    const auto publish = [this, title, rows](const nlohmann::json& pending) {
        const auto facts = result_facts(pending);
        if (run_switched_control_) {
            // printer.cfg already names the new control, which has no tuning until
            // this result is saved: saving is the only outcome that leaves a heater
            // that heats, so it happens at once, with no choice to leave unsaved.
            if (!facts.own_staged) {
                fail_result_lost();
                return;
            }
            spdlog::info("[PIDCal] Control was switched: saving the result at once");
            set_state(State::SAVING);
            send_save_config();
            return;
        }
        result_view_.publish(title, lv_subject_get_string(&subj_result_summary_), rows,
                             helix::calibration::result_choices(facts));
        set_state(State::REVIEW);
    };
    if (!api_) {
        publish(nlohmann::json());
        return;
    }
    api_->advanced().get_save_config_pending_items(
        run_lifetime_.bg_cb("PIDCal.pending", publish),
        run_lifetime_.bg_cb("PIDCal.pending_error",
                            [publish](const MoonrakerError&) { publish(nlohmann::json()); }));
}

void PIDCalibrationPanel::handle_result_save() {
    if (state_ != State::REVIEW || helix::calibration::refuse_result_restart()) {
        return;
    }
    spdlog::info("[PIDCal] Result: Save to Config");
    set_state(State::SAVING);
    // A restart while the page was up drops the staged result: then the save
    // would write nothing of it, and saying "saved" would be false.
    const auto save_if_staged = [this](const nlohmann::json& pending) {
        if (!result_facts(pending).own_staged) {
            fail_result_lost();
            return;
        }
        send_save_config();
    };
    if (!api_) {
        return;
    }
    api_->advanced().get_save_config_pending_items(
        run_lifetime_.bg_cb("PIDCal.save_pending", save_if_staged),
        run_lifetime_.bg_cb("PIDCal.save_pending_error", [save_if_staged](const MoonrakerError&) {
            save_if_staged(nlohmann::json());
        }));
}

helix::calibration::ResultFacts
PIDCalibrationPanel::result_facts(const nlohmann::json& pending) const {
    const std::string heater = run_heater_;
    return helix::calibration::staged_result_facts(
        get_printer_state().get_discovery(), pending, [heater](const std::string& section) {
            return section == heater || section.rfind("pid_profile " + heater + " ", 0) == 0;
        });
}

void PIDCalibrationPanel::fail_result_lost() {
    spdlog::warn("[PIDCal] The staged result is gone; nothing to save");
    lv_subject_set_string(&subj_error_message_,
                          lv_tr("The result is gone: Klipper restarted before it was saved. Run "
                                "the calibration again."));
    set_state(State::ERROR);
}

void PIDCalibrationPanel::handle_result_keep() {
    if (state_ != State::REVIEW) {
        return;
    }
    // Klipper keeps the staged result until a save or a restart; nothing to send.
    spdlog::info("[PIDCal] Result: Keep for Now");
    record_kept_result();
    set_state(State::IDLE);
    helix::nav::go_back();
}

void PIDCalibrationPanel::handle_result_discard() {
    if (state_ != State::REVIEW || helix::calibration::refuse_result_restart()) {
        return;
    }
    const bool drop =
        result_view_.choices().discard == helix::calibration::DiscardMeaning::RestartDropsIt;
    spdlog::info("[PIDCal] Result: Discard (restart={})", drop);
    set_state(State::IDLE);
    if (drop && api_) {
        // A restart drops the staged result, and on a firmware that applied it
        // live it reloads the old values from printer.cfg: the guided run's discard.
        discarder_ = std::make_unique<helix::calibration::MoonrakerRunFinisher>(*api_);
        discarder_->discard_all(
            []() {},
            [](const std::string& err) {
                NOTIFY_ERROR("{}", fmt::format(fmt::runtime(lv_tr("Discard failed: {}")), err));
            });
    }
}

void PIDCalibrationPanel::handle_retry_clicked() {
    spdlog::debug("[PIDCal] Retry clicked");
    set_state(State::IDLE);
}

// PUBLIC METHODS

void PIDCalibrationPanel::on_calibration_result(bool success, float kp, float ki, float kd,
                                                const std::string& error_message) {
    if (success) {
        progress_tracker_.mark_complete();
        lv_subject_set_int(&subj_pid_progress_, 100);
        lv_subject_set_string(&subj_pid_progress_text_, lv_tr("Complete!"));

        // Persist measured rates for future calibrations
        save_calibration_history();

        result_kp_ = kp;
        result_ki_ = ki;
        result_kd_ = kd;

        spdlog::debug("[PIDCal] on_calibration_result: has_old_values_={} old_kp_={:.3f}",
                      has_old_values_, old_kp_);

        // Format values with delta if old values are available
        char val_buf[32];
        format_pid_value(val_buf, sizeof(val_buf), kp, old_kp_);
        lv_subject_set_string(&subj_pid_kp_, val_buf);

        format_pid_value(val_buf, sizeof(val_buf), ki, old_ki_);
        lv_subject_set_string(&subj_pid_ki_, val_buf);

        format_pid_value(val_buf, sizeof(val_buf), kd, old_kd_);
        lv_subject_set_string(&subj_pid_kd_, val_buf);

        // Set human-readable result summary. One whole sentence with both
        // variables as placeholders, and the heater name translated too -- the
        // bare snprintf here left the entire line English in all nine locales.
        const char* heater_label =
            (selected_heater_ == Heater::EXTRUDER) ? lv_tr("extruder") : lv_tr("heated bed");
        const std::string summary =
            fmt::format(lv_tr("Temperature control optimized for {} at {}."), heater_label,
                        helix::units::format_display_temp(target_temp_));
        lv_subject_set_string(&subj_result_summary_, summary.c_str());

        const auto value = [](float v) { return fmt::format("{:.3f}", v); };
        const auto before = [&](float v) { return has_old_values_ ? value(v) : std::string(); };
        show_review({{lv_tr("Response (Kp)"), before(old_kp_), value(kp)},
                     {lv_tr("Correction (Ki)"), before(old_ki_), value(ki)},
                     {lv_tr("Damping (Kd)"), before(old_kd_), value(kd)}});
    } else {
        lv_subject_set_string(&subj_error_message_, error_message.c_str());
        set_state(State::ERROR);
    }
}

// DEMO INJECTION

void PIDCalibrationPanel::inject_demo_results() {
    spdlog::info("[PIDCal] Injecting demo results for screenshot mode");

    // Configure heater selection and target
    selected_heater_ = Heater::EXTRUDER;
    target_temp_ = 200;
    lv_subject_set_int(&subj_heater_is_extruder_, 1);

    // Simulate having old PID values (90% of new) for delta display
    has_old_values_ = true;
    old_kp_ = 20.579f; // ~90% of 22.865
    old_ki_ = 1.163f;  // ~90% of 1.292
    old_kd_ = 91.060f; // ~90% of 101.178

    // Mock extruder PID values (from moonraker_client_mock.cpp:1421-1423)
    float kp = 22.865f;
    float ki = 1.292f;
    float kd = 101.178f;

    result_kp_ = kp;
    result_ki_ = ki;
    result_kd_ = kd;

    // Format values with delta percentages
    char val_buf[32];
    format_pid_value(val_buf, sizeof(val_buf), kp, old_kp_);
    lv_subject_set_string(&subj_pid_kp_, val_buf);

    format_pid_value(val_buf, sizeof(val_buf), ki, old_ki_);
    lv_subject_set_string(&subj_pid_ki_, val_buf);

    format_pid_value(val_buf, sizeof(val_buf), kd, old_kd_);
    lv_subject_set_string(&subj_pid_kd_, val_buf);

    // Set descriptive labels
    lv_subject_set_string(&subj_calibrating_heater_, lv_tr("Extruder PID Tuning"));
    lv_subject_set_string(&subj_result_summary_,
                          fmt::format(lv_tr("Temperature control optimized for {} at {}."),
                                      lv_tr("extruder"), helix::units::format_display_temp(200))
                              .c_str());

    // Go directly to COMPLETE (skip SAVING)
    set_state(State::COMPLETE);
}

// PROGRESS HANDLER

void PIDCalibrationPanel::on_pid_progress(int sample, float tolerance) {
    // First sample callback: progress is counted in samples from here on
    if (!has_sample_progress_) {
        has_sample_progress_ = true;
        spdlog::info("[PIDCal] Sample progress detected");
    }

    // Dynamically adjust estimated total
    if (sample >= pid_estimated_total_) {
        pid_estimated_total_ = sample + 1;
    }

    progress_tracker_.on_sample_progress(sample, pid_estimated_total_);
    update_progress_display();

    spdlog::debug("[PIDCal] Progress: sample={}/{} tolerance={:.3f} bar={}%", sample,
                  pid_estimated_total_, tolerance, progress_tracker_.progress_percent());
}

// PHASE-AWARE PROGRESS TRACKING

lv_subject_t* PIDCalibrationPanel::progress_temp_subject() {
    auto& temps = get_printer_state().temperature_state();
    return selected_heater_ == Heater::EXTRUDER
               ? temps.get_extruder_temp_subject(run_extruder_, progress_temp_lifetime_)
               : temps.get_bed_temp_subject(progress_temp_lifetime_);
}

void PIDCalibrationPanel::start_progress_tracking() {
    stop_progress_tracking();

    lv_subject_t* temp_subj = progress_temp_subject();
    if (!temp_subj) {
        spdlog::warn("[PIDCal] Could not get temperature subject for progress tracking");
        return;
    }

    auto heater_type = (selected_heater_ == Heater::EXTRUDER) ? PidProgressTracker::Heater::EXTRUDER
                                                              : PidProgressTracker::Heater::BED;
    float current_temp = helix::temperature_rules::deci_to_degrees_f(lv_subject_get_int(temp_subj));
    progress_tracker_.start(heater_type, target_temp_, current_temp);

    // Load historical data if available
    auto* config = helix::Config::get_instance();
    const std::string& heater_key = run_heater_;

    // Heat rate from shared ThermalRateManager (ensure loaded from config)
    auto& thermal_mgr = ThermalRateManager::instance();
    thermal_mgr.load_from_config(*config);
    float heat_rate = thermal_mgr.get_model(heater_key).climb_rate();

    // Oscillation duration from PID-specific config path
    std::string osc_path =
        std::string("/calibration/pid_history/") + heater_key + "/oscillation_duration";
    float osc_dur = config->get<float>(osc_path, 0.0f);
    if (heat_rate > 0 && osc_dur > 0) {
        progress_tracker_.set_history(heat_rate, osc_dur);
        spdlog::info("[PIDCal] Loaded historical rates: heat={:.2f} s/deg, osc={:.0f}s", heat_rate,
                     osc_dur);
    }

    attach_progress_tracking();
    spdlog::info("[PIDCal] Progress tracking started (target={}C, start={:.1f}C)", target_temp_,
                 current_temp);
}

void PIDCalibrationPanel::attach_progress_tracking() {
    // Reset lifetime BEFORE observer (CLAUDE.md mandatory ordering)
    progress_temp_lifetime_.reset();
    progress_temp_observer_.reset();
    cancel_eta_timer();

    lv_subject_t* temp_subj = progress_temp_subject();
    if (!temp_subj) {
        spdlog::warn("[PIDCal] Could not get temperature subject for progress tracking");
        return;
    }
    progress_temp_observer_ = helix::ui::observe<int>(
        temp_subj, this,
        [](PIDCalibrationPanel* self, int value) { self->on_progress_temperature(value); },
        progress_temp_lifetime_);

    // Refresh the ETA between temperature reports.
    eta_update_timer_ = lv_timer_create(on_eta_timer_tick, 1000, this);
    update_progress_display();
}

void PIDCalibrationPanel::stop_progress_tracking() {
    // Reset lifetime BEFORE observer (CLAUDE.md mandatory ordering)
    progress_temp_lifetime_.reset();
    progress_temp_observer_.reset();

    cancel_eta_timer();
}

void PIDCalibrationPanel::arm_eta_timer_for_test() {
    cancel_eta_timer();
    eta_update_timer_ = lv_timer_create(on_eta_timer_tick, 1000, this);
}

void PIDCalibrationPanel::cancel_eta_timer() {
    // Neuter rather than delete: the tick runs inside lv_timer_handler, where
    // deleting a timer can corrupt the list (#750, #751). lv_timer_cancel_safe()
    // also no-ops once LVGL is gone, so the destructor can share this.
    if (eta_update_timer_ && lv_is_initialized()) {
        helix::ui::lv_timer_cancel_safe(eta_update_timer_);
    }
    eta_update_timer_ = nullptr;
}

void PIDCalibrationPanel::on_progress_temperature(int temp_tenths) {
    if (state_ != State::CALIBRATING)
        return;

    float temp = helix::temperature_rules::deci_to_degrees_f(temp_tenths);
    uint32_t now = lv_tick_get();

    progress_tracker_.on_temperature(temp, now);
    update_progress_display();
}

void PIDCalibrationPanel::update_progress_display() {
    // MPC_CALIBRATE heats once, switches the heater off, then holds a new target
    // per fan speed. The heat-then-oscillate model behind the PID wording, bar
    // and ETA does not describe that, so an MPC run shows the phases the
    // firmware narrates (on_mpc_progress) and no estimate.
    const bool mpc = selected_method_ == CalibMethod::MPC;
    const bool extruder = selected_heater_ == Heater::EXTRUDER;
    int progress = progress_tracker_.progress_percent();
    // Cap at 95% until actual completion
    if (progress > 95 && progress_tracker_.phase() != PidProgressTracker::Phase::COMPLETE)
        progress = 95;
    if (!mpc)
        lv_subject_set_int(&subj_pid_progress_, progress);

    // Overtime backstop (#988): once a run exceeds its generous per-heater threshold,
    // reassure the user that the printer may still be working and point at the existing
    // Stop button, instead of leaving them staring at a stalled progress bar. The RPC
    // timeout no longer hard-fails, so this is the only "something may be wrong" signal.
    const uint32_t overtime_ms = mpc ? (extruder ? kMpcOvertimeExtruderMs : kMpcOvertimeBedMs)
                                     : (extruder ? kPidOvertimeExtruderMs : kPidOvertimeBedMs);
    if (cal_start_tick_ms_ != 0 && lv_tick_elaps(cal_start_tick_ms_) > overtime_ms) {
        lv_subject_set_string(&subj_pid_progress_text_,
                              lv_tr("Still working... taking longer than usual"));
        lv_subject_set_string(&subj_pid_eta_, lv_tr("Press Stop to end the test"));
        return;
    }
    if (mpc) {
        lv_subject_set_string(&subj_pid_eta_, "");
        return;
    }

    // Status text
    char buf[64];
    auto phase = progress_tracker_.phase();
    if (phase == PidProgressTracker::Phase::HEATING) {
        snprintf(buf, sizeof(buf), lv_tr("Heating to %s... %s"),
                 helix::units::format_display_temp(target_temp_).c_str(),
                 helix::units::format_display_temp(progress_tracker_.last_temp()).c_str());
    } else if (phase == PidProgressTracker::Phase::OSCILLATING) {
        if (has_sample_progress_) {
            snprintf(buf, sizeof(buf), lv_tr("Sample %d/%d"), progress_tracker_.sample_number(),
                     pid_estimated_total_);
        } else {
            snprintf(buf, sizeof(buf), lv_tr("Oscillating... cycle %d/%d"),
                     progress_tracker_.oscillation_count(), PidProgressTracker::kExpectedCycles);
        }
    } else {
        snprintf(buf, sizeof(buf), "%s", lv_tr("Starting..."));
    }
    lv_subject_set_string(&subj_pid_progress_text_, buf);

    // ETA text
    auto eta = progress_tracker_.eta_seconds();
    if (eta.has_value() && *eta > 0) {
        int mins = *eta / 60;
        int secs = *eta % 60;
        char eta_buf[32];
        snprintf(eta_buf, sizeof(eta_buf), "~%d:%02d %s", mins, secs, lv_tr("remaining"));
        lv_subject_set_string(&subj_pid_eta_, eta_buf);
    } else if (progress >= 95) {
        lv_subject_set_string(&subj_pid_eta_, lv_tr("Finishing up..."));
    } else {
        lv_subject_set_string(&subj_pid_eta_, lv_tr("Estimating..."));
    }
}

void PIDCalibrationPanel::on_eta_timer_tick(lv_timer_t* timer) {
    auto* self = static_cast<PIDCalibrationPanel*>(lv_timer_get_user_data(timer));
    if (self->state_ != State::CALIBRATING)
        return;
    self->update_progress_display();
}

// HISTORICAL CALIBRATION DATA PERSISTENCE

void PIDCalibrationPanel::save_calibration_history() {
    auto* config = helix::Config::get_instance();

    float heat_rate = progress_tracker_.measured_heat_rate();
    float osc_duration = progress_tracker_.measured_oscillation_duration();

    // Only save if we have meaningful measurements
    if (heat_rate <= 0 && osc_duration <= 0)
        return;

    const std::string& heater_key = run_heater_;

    // Save heat rate to shared path at /thermal/rates/{heater}/heat_rate
    // The progress tracker's thermal model has both history and measured data,
    // so blended_rate_for_save() handles the 70/30 new/old weighting.
    if (heat_rate > 0) {
        const auto& pid_model = progress_tracker_.thermal_model();
        float blended = pid_model.blended_rate_for_save();
        if (blended <= 0)
            blended = heat_rate;
        std::string heat_path = "/thermal/rates/" + std::string(heater_key) + "/heat_rate";
        config->set<float>(heat_path, blended);
    }

    // Save oscillation duration to PID-specific config path (with blending)
    std::string osc_path =
        std::string("/calibration/pid_history/") + heater_key + "/oscillation_duration";
    float old_osc = config->get<float>(osc_path, 0.0f);
    float new_osc = osc_duration;
    if (old_osc > 0 && osc_duration > 0) {
        new_osc = 0.7f * osc_duration + 0.3f * old_osc;
    }
    if (new_osc > 0) {
        config->set<float>(osc_path, new_osc);
    }
    config->save();

    spdlog::info("[PIDCal] Saved calibration history for {}: heat_rate={:.2f} s/deg, osc={:.0f}s",
                 heater_key, heat_rate, new_osc);
}

// MPC: DETECTION, MIGRATION, CALIBRATION

bool PIDCalibrationPanel::needs_control_migration(ControlType current, CalibMethod target) {
    if (current == ControlType::UNKNOWN)
        return false;
    return (current == ControlType::MPC) != (target == CalibMethod::MPC);
}

std::vector<helix::system::ConfigEdit>
PIDCalibrationPanel::build_control_migration_edits(CalibMethod target, int heater_wattage,
                                                   const std::string& cooling_fan) {
    using helix::system::ConfigEdit;

    // ADD_KEY, not SET_VALUE: SAVE_CONFIG writes `control` into the autosave
    // block, so a real section often names it only in a comment - and SET_VALUE
    // on an absent key fails the whole edit list. ADD_KEY sets it where it
    // exists and adds it where it does not.
    if (target == CalibMethod::MPC) {
        std::vector<ConfigEdit> edits = {
            {ConfigEdit::Type::ADD_KEY, "control", "mpc"},
            {ConfigEdit::Type::ADD_KEY, "heater_power", std::to_string(heater_wattage)},
        };
        const auto fan_edits = build_cooling_fan_edits(cooling_fan);
        edits.insert(edits.end(), fan_edits.begin(), fan_edits.end());
        return edits;
    }

    // heater_power is ours, written by the forward migration. MPC_CALIBRATE's
    // results land in Klipper's autosave block instead, which we never edit and
    // which tolerates them under PID control. The other REMOVE_KEYs cover keys
    // that live in the section itself (cooling_fan from the forward migration,
    // the model from a hand-written config): an MPC key left active there fails
    // Klipper's unused-option check once no MPC object reads it.
    return {
        {ConfigEdit::Type::ADD_KEY, "control", "pid"},
        {ConfigEdit::Type::REMOVE_KEY, "heater_power", ""},
        {ConfigEdit::Type::REMOVE_KEY, "block_heat_capacity", ""},
        {ConfigEdit::Type::REMOVE_KEY, "sensor_responsiveness", ""},
        {ConfigEdit::Type::REMOVE_KEY, "ambient_transfer", ""},
        {ConfigEdit::Type::REMOVE_KEY, "fan_ambient_transfer", ""},
        {ConfigEdit::Type::REMOVE_KEY, "cooling_fan", ""},
    };
}

bool PIDCalibrationPanel::offers_cooling_fan(ControlType current, CalibMethod target,
                                             bool names_cooling_fan, const std::string& part_fan) {
    return current == ControlType::MPC && target == CalibMethod::MPC && !names_cooling_fan &&
           !part_fan.empty();
}

std::vector<helix::system::ConfigEdit>
PIDCalibrationPanel::build_cooling_fan_edits(const std::string& cooling_fan) {
    using helix::system::ConfigEdit;
    if (cooling_fan.empty()) {
        return {};
    }
    // Without cooling_fan, MPC_CALIBRATE measures no fan_ambient_transfer and
    // the model ignores the part fan. A fan the user already named stays.
    return {{ConfigEdit::Type::ADD_IF_ABSENT, "cooling_fan", cooling_fan}};
}

std::vector<helix::system::ConfigEdit>
PIDCalibrationPanel::control_migration_edits(CalibMethod target) const {
    return build_control_migration_edits(target, heater_wattage_, migration_cooling_fan());
}

std::string PIDCalibrationPanel::migration_cooling_fan() const {
    return fan_declined() ? std::string() : mpc_cooling_fan();
}

void PIDCalibrationPanel::update_migration_notice() {
    needs_migration_ = needs_control_migration(current_control_, selected_method_);
    lv_subject_set_int(&subj_needs_migration_, needs_migration_ ? 1 : 0);

    // Heater wattage is an MPC model input, so it is only collected on the way in.
    const bool to_mpc = selected_method_ == CalibMethod::MPC;
    lv_subject_set_int(&subj_show_wattage_, (needs_migration_ && to_mpc) ? 1 : 0);

    update_fan_section_visibility();
    // The part-fan switch starts on where measuring it rides along with a
    // rewrite already happening, and off where it alone would cost a restart.
    if (lv_subject_get_int(subj_fan_row_shown_.get()) == 1 &&
        lv_subject_get_int(subj_fan_locked_.get()) == 0) {
        lv_subject_set_int(&subj_add_cooling_fan_,
                           lv_subject_get_int(subj_offer_cooling_fan_.get()) == 1 ? 0 : 1);
    }
    update_heater_cards();
    update_badges();
    update_cta();
}

void PIDCalibrationPanel::detect_heater_control_type(bool preselect_mpc) {
    if (!api_)
        return;

    const std::string heater = heater_name();
    spdlog::debug("[PIDCal] Querying heater control type for '{}'", heater);

    auto token = lifetime_.token();
    api_->advanced().get_heater_control_type(
        heater,
        [this, token, preselect_mpc](const std::string& type, bool names_cooling_fan) {
            token.defer([this, type, names_cooling_fan, preselect_mpc]() {
                // Query succeeded: the firmware reports a control type, so it supports MPC
                supports_mpc_ = true;
                lv_subject_set_int(&subj_supports_mpc_, 1);

                current_control_ = (type == "mpc") ? ControlType::MPC : ControlType::PID;
                heater_names_cooling_fan_ = names_cooling_fan;
                const auto idx = static_cast<size_t>(selected_heater_);
                heater_control_[idx] = current_control_;
                heater_control_name_[idx] = type;

                if (preselect_mpc) {
                    selected_method_ =
                        default_method(selected_heater_, current_control_, offers_control_switch());
                    lv_subject_set_int(&subj_method_is_mpc_,
                                       selected_method_ == CalibMethod::MPC ? 1 : 0);
                }
                update_migration_notice();

                spdlog::info("[PIDCal] Heater using '{}' control", type);
            });
        },
        [this, token](const MoonrakerError&) {
            // No control type reported: the firmware has no MPC, default to PID
            token.defer([this]() {
                supports_mpc_ = false;
                current_control_ = ControlType::UNKNOWN;
                lv_subject_set_int(&subj_supports_mpc_, 0);
                update_migration_notice();
                spdlog::debug("[PIDCal] Heater control type query failed, defaulting to PID");
            });
        });
}

void PIDCalibrationPanel::start_migration(CalibMethod target, bool adding_fan) {
    if (!api_)
        return;

    const std::string section = heater_name();
    const bool to_mpc = target == CalibMethod::MPC;
    const std::string fan = migration_cooling_fan();
    std::vector<helix::system::ConfigEdit> edits =
        adding_fan ? build_cooling_fan_edits(fan)
                   : build_control_migration_edits(target, heater_wattage_, fan);
    const bool names_fan = to_mpc && !fan.empty();

    // Rewriting `control:` leaves the heater untuned for its new control until
    // this run's result is saved; only the fan line keeps the old tuning valid.
    run_switched_control_ = !adding_fan;
    if (adding_fan) {
        spdlog::info("[PIDCal] Adding cooling_fan='{}' to MPC heater '{}'", fan, section);
    } else if (to_mpc) {
        spdlog::info("[PIDCal] Starting PID->MPC migration for '{}' with heater_power={}W, "
                     "cooling_fan='{}'",
                     section, heater_wattage_, fan);
    } else {
        spdlog::info("[PIDCal] Starting MPC->PID migration for '{}'", section);
    }

    // Calibration starts only once Klipper runs the new control: a value the
    // edit could not make take (a SAVE_CONFIG copy that overrides it) or a
    // Klipper left in error reverts the edit instead.
    std::vector<helix::system::ExpectedSetting> expected;
    if (!adding_fan)
        expected.push_back({section, "control", to_mpc ? "mpc" : "pid"});

    EmergencyStopOverlay::instance().suppress_recovery_dialog(helix::recovery_suppression::EXTRA);

    // The answer arrives on the main thread, and not at all once the panel is gone; a run
    // that has been left or aborted since is not this migration's to continue.
    auto token = run_lifetime_.token();
    applier_.set_restart_timeout_ms(migration_restart_timeout_ms_);
    const bool started = applier_.apply(
        *api_,
        helix::settings_apply::rules::restart_only(section, std::move(edits), std::move(expected)),
        [this, token, target, names_fan](const helix::settings_apply::Result& result) {
            token.defer("PIDCal::migration_done", [this, target, names_fan, result]() {
                if (result.outcome != helix::settings_apply::Outcome::Applied) {
                    spdlog::error("[PIDCal] Migration failed: {}", result.error);
                    lv_subject_set_string(&subj_error_message_, result.error.c_str());
                    set_state(State::ERROR);
                    return;
                }
                current_control_ =
                    (target == CalibMethod::MPC) ? ControlType::MPC : ControlType::PID;
                heater_names_cooling_fan_ = names_fan;
                update_migration_notice();
                spdlog::info("[PIDCal] Migration complete, starting calibration");
                begin_calibration_when_ready(target);
            });
        });
    if (!started) {
        spdlog::error("[PIDCal] Migration not started: another config change is in flight");
        lv_subject_set_string(&subj_error_message_, lv_tr("Failed to save configuration"));
        set_state(State::ERROR);
    }
}

void PIDCalibrationPanel::send_mpc_calibrate() {
    if (!api_) {
        spdlog::error("[PIDCal] No IMoonrakerAPI for MPC calibration");
        lv_subject_set_string(&subj_error_message_, "No printer connection");
        set_state(State::ERROR);
        return;
    }

    const std::string& heater = run_heater_;
    const char* label = (selected_heater_ == Heater::EXTRUDER)
                            ? lv_tr("Extruder MPC Calibration")
                            : lv_tr("Heated Bed MPC Calibration");
    lv_subject_set_string(&subj_calibrating_heater_, label);

    spdlog::info("[PIDCal] Starting MPC calibration: {} at {}°C, fan_breakpoints={}", heater,
                 target_temp_, fan_breakpoints_);

    auto token = run_lifetime_.token();
    const uint32_t run = run_generation_;
    api_->advanced().start_mpc_calibrate(
        heater, target_temp_, fan_breakpoints_,
        [this, token, run](const MoonrakerAdvancedAPI::MPCResult& result) {
            token.defer([this, run, result]() {
                if (state_ != State::CALIBRATING || run != run_generation_)
                    return;
                on_mpc_result(result);
            });
        },
        [this, token, run](const MoonrakerError& err) {
            std::string msg = err.message;
            token.defer([this, run, msg]() {
                if (state_ != State::CALIBRATING || run != run_generation_)
                    return;
                spdlog::error("[PIDCal] MPC calibration failed: {}", msg);
                lv_subject_set_string(&subj_error_message_, msg.c_str());
                set_state(State::ERROR);
            });
        },
        [this, token, run](int phase, int total, const std::string& desc) {
            token.defer([this, run, phase, total, desc]() {
                if (run == run_generation_)
                    on_mpc_progress(phase, total, desc);
            });
        });
}

void PIDCalibrationPanel::on_mpc_result(const MoonrakerAdvancedAPI::MPCResult& result) {
    mpc_result_ = result;
    lv_subject_set_int(&subj_pid_progress_, 100);
    lv_subject_set_string(&subj_pid_progress_text_, lv_tr("Complete!"));

    char buf[32];
    snprintf(buf, sizeof(buf), "%.4f J/K", result.block_heat_capacity);
    lv_subject_set_string(&subj_mpc_heat_capacity_, buf);
    snprintf(buf, sizeof(buf), "%.6f K/s/K", result.sensor_responsiveness);
    lv_subject_set_string(&subj_mpc_sensor_resp_, buf);
    snprintf(buf, sizeof(buf), "%.6f W/K", result.ambient_transfer);
    lv_subject_set_string(&subj_mpc_ambient_transfer_, buf);
    lv_subject_set_string(&subj_mpc_fan_transfer_, result.fan_ambient_transfer.c_str());

    const char* heater_label =
        (selected_heater_ == Heater::EXTRUDER) ? lv_tr("extruder") : lv_tr("heated bed");
    const std::string summary =
        fmt::format(lv_tr("MPC thermal model calibrated for {} at {}."), heater_label,
                    helix::units::format_display_temp(target_temp_));
    lv_subject_set_string(&subj_result_summary_, summary.c_str());

    spdlog::info("[PIDCal] MPC result: heat_cap={:.4f} sensor_resp={:.6f} ambient={:.6f} fan='{}'",
                 result.block_heat_capacity, result.sensor_responsiveness, result.ambient_transfer,
                 result.fan_ambient_transfer);

    show_review(
        {{lv_tr("Heat Capacity"), "", lv_subject_get_string(&subj_mpc_heat_capacity_)},
         {lv_tr("Sensor Response"), "", lv_subject_get_string(&subj_mpc_sensor_resp_)},
         {lv_tr("Ambient Transfer"), "", lv_subject_get_string(&subj_mpc_ambient_transfer_)},
         {lv_tr("Fan Transfer"), "", result.fan_ambient_transfer}});
}

void PIDCalibrationPanel::on_mpc_progress(int phase, int total_phases, const std::string& desc) {
    if (!has_sample_progress_) {
        has_sample_progress_ = true;
        spdlog::info("[PIDCal] MPC phase progress detected");
    }

    int progress = 0;
    if (total_phases > 0) {
        progress = (phase * 100) / total_phases;
    }
    if (progress > 95)
        progress = 95;
    lv_subject_set_int(&subj_pid_progress_, progress);
    lv_subject_set_string(&subj_pid_progress_text_, desc.c_str());

    spdlog::debug("[PIDCal] MPC progress: phase={}/{} desc='{}' bar={}%", phase, total_phases, desc,
                  progress);
}

// MPC: METHOD / WATTAGE / FAN HANDLERS

void PIDCalibrationPanel::handle_method_pid_clicked() {
    if (state_ != State::IDLE)
        return;
    spdlog::debug("[PIDCal] PID method selected");
    selected_method_ = CalibMethod::PID;
    lv_subject_set_int(&subj_method_is_mpc_, 0);
    update_migration_notice();
}

void PIDCalibrationPanel::handle_method_mpc_clicked() {
    if (state_ != State::IDLE)
        return;
    spdlog::debug("[PIDCal] MPC method selected");
    selected_method_ = CalibMethod::MPC;
    lv_subject_set_int(&subj_method_is_mpc_, 1);
    update_migration_notice();
    // Re-read the control type in case the config changed since activation
    detect_heater_control_type(false);
}

void PIDCalibrationPanel::handle_wattage_up() {
    if (state_ != State::IDLE)
        return;
    if (heater_wattage_ < kWattageMax) {
        heater_wattage_ += kWattageStep;
        update_wattage_display();
        spdlog::debug("[PIDCal] Wattage: {}W", heater_wattage_);
    }
}

void PIDCalibrationPanel::handle_wattage_down() {
    if (state_ != State::IDLE)
        return;
    if (heater_wattage_ > kWattageMin) {
        heater_wattage_ -= kWattageStep;
        update_wattage_display();
        spdlog::debug("[PIDCal] Wattage: {}W", heater_wattage_);
    }
}

void PIDCalibrationPanel::handle_fan_quick_clicked() {
    if (state_ != State::IDLE)
        return;
    fan_breakpoints_ = kFanBpQuick;
    lv_subject_set_int(&subj_fan_is_quick_, 1);
    lv_subject_set_int(&subj_fan_is_detailed_, 0);
    lv_subject_set_int(&subj_fan_is_thorough_, 0);
    spdlog::debug("[PIDCal] Fan breakpoints: {} (Quick)", fan_breakpoints_);
}

void PIDCalibrationPanel::handle_fan_detailed_clicked() {
    if (state_ != State::IDLE)
        return;
    fan_breakpoints_ = kFanBpDetailed;
    lv_subject_set_int(&subj_fan_is_quick_, 0);
    lv_subject_set_int(&subj_fan_is_detailed_, 1);
    lv_subject_set_int(&subj_fan_is_thorough_, 0);
    spdlog::debug("[PIDCal] Fan breakpoints: {} (Detailed)", fan_breakpoints_);
}

void PIDCalibrationPanel::handle_fan_thorough_clicked() {
    if (state_ != State::IDLE)
        return;
    fan_breakpoints_ = kFanBpThorough;
    lv_subject_set_int(&subj_fan_is_quick_, 0);
    lv_subject_set_int(&subj_fan_is_detailed_, 0);
    lv_subject_set_int(&subj_fan_is_thorough_, 1);
    spdlog::debug("[PIDCal] Fan breakpoints: {} (Thorough)", fan_breakpoints_);
}

// INTRO, SWITCH PAGE AND ADVANCED

bool PIDCalibrationPanel::offers_control_switch() const {
    // Switching rewrites the heater's config section, which firmware that
    // supervises HelixScreen owns (#2154): there each heater keeps its control.
    return supports_mpc_ && !helix::firmware_supervised();
}

PIDCalibrationPanel::CalibMethod
PIDCalibrationPanel::default_method(Heater heater, ControlType current, bool supports_mpc) {
    if (heater == Heater::EXTRUDER && supports_mpc) {
        return CalibMethod::MPC;
    }
    return current == ControlType::MPC ? CalibMethod::MPC : CalibMethod::PID;
}

PIDCalibrationPanel::HeaterNote PIDCalibrationPanel::heater_note(ControlType current,
                                                                 CalibMethod target) {
    if (needs_control_migration(current, target)) {
        return target == CalibMethod::MPC ? HeaterNote::SwitchesToMpc : HeaterNote::SwitchesToPid;
    }
    return target == CalibMethod::MPC ? HeaterNote::StaysMpc : HeaterNote::StaysPid;
}

void PIDCalibrationPanel::set_page(Page page) {
    page_ = page;
    lv_subject_set_int(&subj_page_, static_cast<int>(page));
}

int PIDCalibrationPanel::preset_temp(int slot) const {
    // What the slot prints at, branded product included; an unknown material
    // tunes at a common working temperature.
    const auto temps = helix::presets::slot_temps(slot);
    if (selected_heater_ == Heater::EXTRUDER) {
        return temps ? temps->nozzle : 200;
    }
    return temps ? temps->bed : 60;
}

void PIDCalibrationPanel::refresh_preset_temps() {
    for (size_t i = 0; i < subj_preset_deg_.size(); ++i) {
        lv_subject_set_string(
            &subj_preset_deg_[i],
            helix::units::format_display_temp(preset_temp(static_cast<int>(i))).c_str());
    }
}

void PIDCalibrationPanel::select_preset(int slot) {
    if (state_ != State::IDLE || slot < 0 || slot >= helix::presets::kPresetCount) {
        return;
    }
    lv_subject_set_int(&subj_preset_sel_, slot);
    handle_preset_clicked(preset_temp(slot), helix::presets::name(slot).c_str());
}

void PIDCalibrationPanel::refresh_heater_controls() {
    if (!api_) {
        return;
    }
    const std::array<std::string, 2> names = {nozzle_heater_name(), "heater_bed"};
    auto token = lifetime_.token();
    for (size_t idx = 0; idx < names.size(); ++idx) {
        api_->advanced().get_heater_control_type(
            names[idx],
            [this, token, idx](const std::string& type, bool) {
                token.defer([this, idx, type]() {
                    heater_control_[idx] = type == "mpc" ? ControlType::MPC : ControlType::PID;
                    heater_control_name_[idx] = type;
                    update_heater_cards();
                });
            },
            [](const MoonrakerError& err) {
                spdlog::debug("[PIDCal] Heater control type unavailable: {}", err.message);
            });
    }
}

void PIDCalibrationPanel::update_heater_cards() {
    const auto* last = helix::calibration::CalibrationHistory::instance().entry("heaters");
    auto last_tuned = [last](const std::string& heater) -> std::string {
        if (last && last->values.is_object() && last->values.contains(heater)) {
            // A heater tuned since the entry was last written has its own date.
            const auto& body = last->values[heater];
            const std::string text = helix::json_util::safe_string(body, "date", last->date);
            const auto date = helix::calibration::parse_iso_date(text);
            return date ? helix::locale::format_localized_month_day(&*date) : text;
        }
        return lv_tr("never");
    };
    auto today = [&](size_t idx, const std::string& heater) -> std::string {
        std::string control = heater_control_name_[idx];
        if (control.empty()) {
            return fmt::format(fmt::runtime(lv_tr("Last tuned {}")), last_tuned(heater));
        }
        std::transform(control.begin(), control.end(), control.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        return fmt::format(fmt::runtime(lv_tr("Today: {} · last tuned {}")), control,
                           last_tuned(heater));
    };
    auto note = [&](Heater heater, helix::Subject& text, helix::Subject& warn) {
        if (heater_locked(heater)) {
            lv_subject_set_string(&text, lv_tr("The printer's firmware does not allow tuning it"));
            lv_subject_set_int(&warn, 0);
            return;
        }
        const auto idx = static_cast<size_t>(heater);
        const CalibMethod target =
            selected_heater_ == heater
                ? selected_method_
                : default_method(heater, heater_control_[idx], offers_control_switch());
        const char* words = "";
        switch (heater_note(heater_control_[idx], target)) {
        case HeaterNote::StaysPid:
            words = lv_tr("Stays on PID");
            break;
        case HeaterNote::StaysMpc:
            words = lv_tr("Stays on MPC");
            break;
        case HeaterNote::SwitchesToMpc:
            words = lv_tr("Will switch to MPC (more stable)");
            break;
        case HeaterNote::SwitchesToPid:
            words = lv_tr("Will switch to PID");
            break;
        }
        lv_subject_set_string(&text, words);
        lv_subject_set_int(&warn, needs_control_migration(heater_control_[idx], target) ? 1 : 0);
    };

    lv_subject_set_string(&subj_nozzle_today_, today(0, nozzle_heater_name()).c_str());
    lv_subject_set_string(&subj_bed_today_, today(1, "heater_bed").c_str());
    note(Heater::EXTRUDER, subj_nozzle_note_, subj_nozzle_note_warn_);
    note(Heater::BED, subj_bed_note_, subj_bed_note_warn_);
    lv_subject_set_int(&subj_nozzle_locked_, heater_locked(Heater::EXTRUDER) ? 1 : 0);
    lv_subject_set_int(&subj_bed_locked_, heater_locked(Heater::BED) ? 1 : 0);
    lv_subject_set_int(&subj_selected_locked_, heater_locked(selected_heater_) ? 1 : 0);
}

bool PIDCalibrationPanel::heater_locked(Heater heater) const {
    return api_ && !api_->hardware().pid_calibrate_allowed(
                       heater == Heater::BED ? "heater_bed" : nozzle_heater_name());
}

void PIDCalibrationPanel::update_badges() {
    const bool mpc = selected_method_ == CalibMethod::MPC;
    const int minutes = estimated_minutes(selected_method_);
    lv_subject_set_string(
        &subj_duration_text_,
        helix::calibration::time_away_line(helix::calibration::AwayKind::Runs, minutes).c_str());
    lv_subject_set_string(&subj_heats_to_text_,
                          fmt::format(fmt::runtime(lv_tr("heats to {}")),
                                      helix::units::format_display_temp(target_temp_))
                              .c_str());
    lv_subject_set_string(
        &subj_method_text_,
        fmt::format(fmt::runtime(lv_tr("method: {}")), mpc ? "MPC" : "PID").c_str());
}

void PIDCalibrationPanel::update_cta() {
    const char* text = lv_tr("Calibrate bed");
    if (selected_heater_ == Heater::EXTRUDER) {
        text = (needs_migration_ && selected_method_ == CalibMethod::MPC)
                   ? lv_tr("Next")
                   : lv_tr("Calibrate nozzle");
    }
    lv_subject_set_string(&subj_cta_text_, text);
    // The footer warns whenever Start rewrites printer.cfg first.
    lv_subject_set_string(&subj_restart_note_,
                          (needs_migration_ || adding_cooling_fan())
                              ? lv_tr("Changes printer.cfg and restarts Klipper first")
                              : "");
}

void PIDCalibrationPanel::show_switch_page() {
    // No printer-database heater power exists yet, so the page always asks.
    lv_subject_set_int(&subj_power_known_, 0);
    lv_subject_set_string(&subj_power_source_, "");
    update_switch_ready();
    refresh_switch_text();
    set_page(Page::SWITCH_MPC);
}

void PIDCalibrationPanel::refresh_translated_text() {
    update_heater_cards();
    update_badges();
    update_cta();
    refresh_switch_text();
}

void PIDCalibrationPanel::refresh_switch_text() {
    for (size_t i = 0; i < subj_power_chip_.size(); ++i) {
        const std::string label = i < kPowerChoicesW.size() ? fmt::format("{} W", kPowerChoicesW[i])
                                                            : std::string(lv_tr("Other"));
        lv_subject_set_string(&subj_power_chip_[i], label.c_str());
    }
    lv_subject_set_string(&subj_switch_step_gets_, fmt::format(" {} ", lv_tr("gets")).c_str());
    lv_subject_set_string(&subj_switch_step_power_,
                          fmt::format(" {}", lv_tr("and the heater power")).c_str());
    lv_subject_set_string(&subj_switch_run_text_,
                          fmt::format(fmt::runtime(lv_tr("Calibration runs at {}, about {} min")),
                                      helix::units::format_display_temp(target_temp_),
                                      estimated_minutes(CalibMethod::MPC))
                              .c_str());
}

int PIDCalibrationPanel::estimated_minutes(CalibMethod method) const {
    helix::calibration::HeaterPricing heater =
        helix::calibration::price_heater(get_printer_state(), heater_name(), target_temp_);
    heater.mpc = method == CalibMethod::MPC;
    heater.measure_fan = lv_subject_get_int(subj_fan_row_shown_.get()) == 1 &&
                         lv_subject_get_int(subj_add_cooling_fan_.get()) == 1;
    return helix::calibration::heaters_step_minutes({heater});
}

void PIDCalibrationPanel::handle_back_clicked() {
    if (state_ == State::IDLE && page_ != Page::INTRO) {
        set_page(Page::INTRO);
        return;
    }
    helix::nav::go_back();
}

void PIDCalibrationPanel::handle_measure_fan_row_clicked() {
    if (state_ != State::IDLE || lv_subject_get_int(subj_fan_locked_.get()) == 1) {
        return;
    }
    const int on = lv_subject_get_int(subj_add_cooling_fan_.get()) == 1 ? 0 : 1;
    lv_subject_set_int(&subj_add_cooling_fan_, on);
    spdlog::debug("[PIDCal] Measure part fan: {}", on == 1);
    update_badges();
    update_cta();
}

void PIDCalibrationPanel::handle_power_pick(int pick) {
    if (state_ != State::IDLE || pick < 1 || pick > kPowerPickOther) {
        return;
    }
    if (pick <= static_cast<int>(kPowerChoicesW.size())) {
        heater_wattage_ = kPowerChoicesW[static_cast<size_t>(pick - 1)];
    }
    lv_subject_set_int(&subj_power_pick_, pick);
    update_switch_ready();
    update_wattage_display();
    spdlog::debug("[PIDCal] Heater power pick {} ({} W)", pick, heater_wattage_);
}

void PIDCalibrationPanel::handle_power_change() {
    lv_subject_set_int(&subj_power_known_, 0);
    update_switch_ready();
}

void PIDCalibrationPanel::update_switch_ready() {
    const bool ready = lv_subject_get_int(subj_power_known_.get()) == 1 ||
                       lv_subject_get_int(subj_power_pick_.get()) != 0;
    lv_subject_set_int(&subj_switch_ready_, ready ? 1 : 0);
}

void PIDCalibrationPanel::handle_keep_pid_clicked() {
    if (state_ != State::IDLE) {
        return;
    }
    spdlog::info("[PIDCal] Keeping PID");
    selected_method_ = CalibMethod::PID;
    lv_subject_set_int(&subj_method_is_mpc_, 0);
    update_migration_notice();
    set_page(Page::INTRO);
}

void PIDCalibrationPanel::handle_switch_mpc_clicked() {
    if (state_ != State::IDLE || page_ != Page::SWITCH_MPC) {
        return;
    }
    if (lv_subject_get_int(subj_switch_ready_.get()) == 0 || nozzle_heat_refused()) {
        return;
    }
    set_page(Page::INTRO);
    if (!needs_migration_ || selected_method_ != CalibMethod::MPC) {
        spdlog::warn("[PIDCal] Switch to MPC no longer applies; nothing changed");
        return;
    }
    set_state(State::MIGRATING);
    start_migration(CalibMethod::MPC, false);
}

// EVENT CALLBACKS

void PIDCalibrationPanel::on_fan_slider_changed(lv_event_t* e) {
    auto* panel = &get_global_pid_cal_panel();
    auto* slider = lv_event_get_target_obj(e);
    int speed = lv_slider_get_value(slider);
    panel->fan_speed_ = speed;
    panel->update_fan_slider(speed);
    spdlog::debug("[PIDCal] Fan speed set to {}%", speed);
}

void PIDCalibrationPanel::on_pid_preset_material(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[PIDCal] on_pid_preset_material");
    // The chip's tap index is the preset slot; select_preset() drops one out of range.
    get_global_pid_cal_panel().select_preset(helix::ui::event_user_int(e).value_or(-1));
    LVGL_SAFE_EVENT_CB_END();
}

static PIDCalibrationPanel* existing_pid_cal_panel() {
    return helix::lazy_global_if_exists<PIDCalibrationPanel>();
}

PIDCalibrationPanel& get_global_pid_cal_panel() {
    return helix::lazy_global<PIDCalibrationPanel>("PIDCalibrationPanel");
}
