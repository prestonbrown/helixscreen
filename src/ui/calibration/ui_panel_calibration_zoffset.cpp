// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_calibration_zoffset.h"

#include "ui_callback_helpers.h"
#include "ui_emergency_stop.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_panel_console.h"
#include "ui_temperature_utils.h"

#include "ams_error.h"
#include "app_globals.h"
#include "bed_plate_context.h"
#include "calibration_config_results.h"
#include "calibration_history_store.h"
#include "calibration_run_steps.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "display_numbering.h"
#include "lvgl.h"
#include "moonraker_api.h"
#include "motion_presets.h"
#include "observe_language.h"
#include "platform_info.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "probe_preparation.h"
#include "probe_sensor_manager.h"
#include "probe_sensor_types.h"
#include "tool_offsets.h"
#include "tool_state.h"
#include "toolhead_homing.h"
#include "ui/ui_widget_helpers.h"
#include "z_offset_calibration_approach.h"
#include "z_offset_persistence.h"
#include "z_offset_utils.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>

using namespace helix;
using helix::ui::observe;

// STATIC STATE

static bool s_callbacks_registered = false;

// A scan probe's ACCEPT replies only after its post-test sweep (an Eddy coil
// sweep), which can outlast the default timeout.
static constexpr uint32_t kAcceptTimeoutMs = IAdvancedAPI::kProbingTimeoutMs;

/// Default bed temperature for calibration warm-up (°C)
static constexpr int kDefaultWarmBedTemp = 45;

// CONSTRUCTOR / DESTRUCTOR

ZOffsetCalibrationPanel::~ZOffsetCalibrationPanel() {
    // Applying [L011]: No mutex in destructors

    // Deinitialize subjects to disconnect observers before we're destroyed
    if (subjects_initialized_) {
        subjects_.deinit_all();
        subjects_initialized_ = false;
    }

    // ObserverGuard members automatically remove observers on destruction

    // Clear widget pointers (owned by LVGL)
    overlay_root_ = nullptr;
}

// SUBJECT REGISTRATION

void ZOffsetCalibrationPanel::init_subjects() {
    if (subjects_initialized_) {
        spdlog::debug("[ZOffsetCal] Subjects already initialized");
        return;
    }

    spdlog::debug("[ZOffsetCal] Initializing subjects");

    UI_MANAGED_SUBJECT_INT(cal_state_subject_, 0, "zoffset_cal_state", subjects_);
    // Warm bed toggle (default off)
    UI_MANAGED_SUBJECT_INT(warm_bed_subject_, 0, "zoffset_warm_bed", subjects_);
    UI_MANAGED_SUBJECT_STRING(saved_text_subject_, saved_text_buf_, "", "zoffset_saved_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(z_text_subject_, z_text_buf_, "0.000", "zoffset_z_text", subjects_);
    UI_MANAGED_SUBJECT_STRING(final_text_subject_, final_text_buf_, "", "zoffset_final_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(error_text_subject_, error_text_buf_, "", "zoffset_error_text",
                              subjects_);
    UI_MANAGED_SUBJECT_INT(run_mode_subject_, 0, "zoffset_cal_run_mode", subjects_);
    UI_MANAGED_SUBJECT_INT(accepting_subject_, 0, "zoffset_accepting", subjects_);
    result_view_.init_subjects(subjects_);
    UI_MANAGED_SUBJECT_INT(not_run_subject_, 1, "zoffset_not_run", subjects_);
    UI_MANAGED_SUBJECT_STRING(back_text_subject_, back_text_buf_, lv_tr("Abort"),
                              "zoffset_back_text", subjects_);
    UI_MANAGED_SUBJECT_INT(run_step_count_subject_, 1, "zoffset_run_step_count", subjects_);
    UI_MANAGED_SUBJECT_INT(run_step_current_subject_, 0, "zoffset_run_step_current", subjects_);
    UI_MANAGED_SUBJECT_STRING(run_subtitle_subject_, run_subtitle_buf_, "", "zoffset_run_subtitle",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(run_subtitle_short_subject_, run_subtitle_short_buf_, "",
                              "zoffset_run_subtitle_short", subjects_);
    UI_MANAGED_SUBJECT_INT(step_subject_, ztape::kDefaultStepIndex, "zoffset_step", subjects_);
    UI_MANAGED_SUBJECT_INT(step_microns_subject_, ztape::step_microns(ztape::kDefaultStepIndex),
                           "zoffset_step_microns", subjects_);
    UI_MANAGED_SUBJECT_INT(z_microns_subject_, 0, "zoffset_z_microns", subjects_);
    UI_MANAGED_SUBJECT_INT(estimate_subject_, ztape::kNoEstimate, "zoffset_estimate", subjects_);
    UI_MANAGED_SUBJECT_STRING(guide_text_subject_, guide_text_buf_, "", "zoffset_guide_text",
                              subjects_);
    UI_MANAGED_SUBJECT_STRING(guide_short_subject_, guide_short_buf_, "", "zoffset_guide_short",
                              subjects_);
    UI_MANAGED_SUBJECT_INT(guide_tone_subject_, 0, "zoffset_guide_tone", subjects_);

    subjects_initialized_ = true;

    if (!s_callbacks_registered) {
        register_xml_callbacks({
            {"on_zoffset_start_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_start_clicked(); }},
            {"on_zoffset_abort_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_abort_clicked(); }},
            {"on_zoffset_accept_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_accept_clicked(); }},
            {"on_zoffset_result_save",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_result_save(); }},
            {"on_zoffset_result_keep",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_result_keep(); }},
            {"on_zoffset_result_discard",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_result_discard(); }},
            {"on_zoffset_done_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_done_clicked(); }},
            {"on_zoffset_console_clicked",
             [](lv_event_t*) {
#if HELIX_HAS_CONSOLE
                 get_global_console_panel().show(lv_screen_active());
#endif
             }},
            {"on_zoffset_retry_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_retry_clicked(); }},
            {"on_zoffset_continue_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_continue_clicked(); }},
            {"on_zoffset_step_pick",
             [](lv_event_t* e) {
                 const char* idx = static_cast<const char*>(lv_event_get_user_data(e));
                 if (idx) {
                     get_global_zoffset_cal_panel().handle_step_pick(
                         static_cast<int>(strtol(idx, nullptr, 10)));
                 }
             }},
            // user_data "1" raises the nozzle off the bed, "-1" lowers it
            {"on_zoffset_nudge",
             [](lv_event_t* e) {
                 if (auto direction = helix::ui::event_user_int(e)) {
                     get_global_zoffset_cal_panel().handle_nudge(*direction);
                 }
             }},
            {"on_zoffset_back_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_back_clicked(); }},
            {"on_zoffset_skip_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_skip_clicked(); }},
            {"on_zoffset_warm_bed_toggled",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_warm_bed_toggled(); }},
        });

        s_callbacks_registered = true;
    }

    spdlog::debug("[ZOffsetCal] Subjects and callbacks registered");
}

// CREATE / SETUP

lv_obj_t* ZOffsetCalibrationPanel::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }
    // A guided run's step covers the navigation bar, as the run's own pages do.
    if (run_done_) {
        helix::nav::set_overlay_width_unmanaged(overlay_root_);
    }
    setup_widgets();
    return overlay_root_;
}

void ZOffsetCalibrationPanel::setup_widgets() {
    if (!overlay_root_) {
        spdlog::error("[ZOffsetCal] NULL overlay_root_");
        return;
    }

    // State visibility is handled via XML subject bindings
    // Event handlers are registered via init_subjects() before XML creation

    if (!run_in_progress()) {
        reset_result_texts();
    }

    // A rebuild mid-run keeps the run, its timeout and its readouts: the probe is
    // still going on the printer.
    if (run_in_progress()) {
        lv_subject_set_int(&cal_state_subject_, static_cast<int>(state_));
        if (state_ == State::ADJUSTING) {
            show_saved_z_offset();
        }
    } else {
        set_state(State::IDLE);
    }

    // Subscribe to manual_probe state changes from Klipper
    // This replaces the fake timer with real state tracking
    PrinterState& ps = get_printer_state();

    manual_probe_active_observer_ = observe<int>(
        ps.calibration_state().get_manual_probe_active_subject(), this,
        [](ZOffsetCalibrationPanel* self, int is_active) {
            spdlog::debug("[ZOffsetCal] manual_probe_active changed: {}", is_active);

            if (is_active && (self->state_ == State::PROBING || self->state_ == State::IDLE ||
                              self->state_ == State::CONSOLE_ONLY)) {
                // Klipper is in manual probe mode — either we initiated it (PROBING)
                // or it was already active when we opened (IDLE, e.g. started from Mainsail)
                spdlog::info("[ZOffsetCal] Manual probe active, entering adjustment phase "
                             "(was {})",
                             self->state_ == State::PROBING ? "PROBING" : "IDLE");
                if (self->state_ != State::PROBING) {
                    self->latch_run_strategy();
                }
                const bool external = self->state_ != State::PROBING;
                self->set_state(State::ADJUSTING);
                if (external) {
                    self->take_over_session();
                }

                self->show_saved_z_offset();
            } else if (!is_active && self->state_ == State::ADJUSTING) {
                // Manual probe mode ended externally (G28 from console, printer error, ABORT from
                // macros) The state should already have been changed by button handlers for
                // user-initiated actions, but this catches cases where Klipper ends the session
                // externally
                spdlog::info("[ZOffsetCal] Manual probe ended externally, returning to IDLE");
                self->set_state(State::IDLE);
                self->leave_run_unaccepted();
            }
        },
        ps.get_subjects_lifetime());

    manual_probe_z_observer_ = observe<int>(
        ps.calibration_state().get_manual_probe_z_position_subject(), this,
        [](ZOffsetCalibrationPanel* self, int z_microns) {
            // Only update Z display when in ADJUSTING state
            if (self->state_ != State::ADJUSTING)
                return;

            // Z position is stored in microns (multiply by 0.001 to get mm)
            float z_mm = static_cast<float>(z_microns) * 0.001f;

            spdlog::trace("[ZOffsetCal] Z position from Klipper: {:.3f}mm", z_mm);
            self->update_z_position(z_mm);
        },
        ps.get_subjects_lifetime());

    // Texts formatted here from translated strings follow a live language switch;
    // the XML around them re-translates itself.
    language_observer_ = helix::ui::observe_language_change(
        this, [](ZOffsetCalibrationPanel* self) { self->render_translated_texts(); });
    // A rebuilt tree (hot reload, layout change) shows them again too: the run
    // header applies its literal subtitle after its binding.
    render_translated_texts();

    spdlog::debug("[ZOffsetCal] Widget setup complete");
}

// LIFECYCLE HOOKS

void ZOffsetCalibrationPanel::set_readout(helix::Subject& subject, const char* text) {
    if (subjects_initialized_) {
        lv_subject_set_string(&subject, text);
    }
}

void ZOffsetCalibrationPanel::reset_result_texts() {
    set_readout(final_text_subject_, lv_tr("Accepted Z Position: 0.000"));
    set_readout(error_text_subject_, lv_tr("An error occurred during calibration."));
}

void ZOffsetCalibrationPanel::show_saved_z_offset() {
    // The snapshot from before this calibration.
    const int saved_microns = get_printer_state().get_configured_z_offset_microns();
    set_readout(saved_text_subject_,
                helix::calibration::format_z_offset(saved_microns / 1000.0).c_str());
    spdlog::debug("[ZOffsetCal] Saved z-offset: {} microns ({} mm)", saved_microns,
                  saved_microns / 1000.0);
}

void ZOffsetCalibrationPanel::on_activate() {
    // Call base class first
    OverlayBase::on_activate();

    spdlog::debug("[ZOffsetCal] on_activate()");
    // A run's step starts on the activation its open queued, and only that one.
    const bool start_run = std::exchange(run_start_pending_, false) && run_done_;

    // A wake from the screensaver resumes what the panel showed: a warm-up, a
    // probe, a save or a result that landed behind it, and the reference-tool
    // question if it was open.
    const bool waking = take_wake();
    if ((waking && state_ != State::IDLE) || run_in_progress()) {
        spdlog::info("[ZOffsetCal] Woke - keeping state {}", static_cast<int>(state_));
        return;
    }
    if (!waking) {
        close_tool_confirm();
    }

    // If manual probe is already active (e.g., started from Mainsail before HelixScreen
    // launched), skip to ADJUSTING with the current Z position instead of resetting to IDLE
    auto& ps = get_printer_state();
    if (lv_subject_get_int(ps.calibration_state().get_manual_probe_active_subject()) == 1) {
        spdlog::info("[ZOffsetCal] Manual probe already active, resuming in ADJUSTING state");
        int z_microns =
            lv_subject_get_int(ps.calibration_state().get_manual_probe_z_position_subject());
        current_z_ = z_microns / 1000.0f;
        latch_run_strategy();
        set_state(State::ADJUSTING);
        take_over_session();
        update_z_position(current_z_);
        return;
    }

    // Normal activation: reset to idle state
    set_state(State::IDLE);

    // Reset Z position display and tracking
    current_z_ = 0.0f;
    final_offset_ = 0.0f;
    cumulative_z_delta_ = 0.0f;
    set_readout(z_text_subject_, "0.000");

    if (subjects_initialized_) {
        lv_subject_set_int(&z_microns_subject_, 0);
    }

    // The paper test intro would promise a calibration this panel cannot run.
    if (show_console_only_notice()) {
        return;
    }

    if (start_run) {
        spdlog::info("[ZOffsetCal] Guided run: starting without the intro");
        start_calibration();
    }
}

void ZOffsetCalibrationPanel::on_deactivating(DeactivateReason reason) {
    spdlog::debug("[ZOffsetCal] on_deactivating({})", deactivate_reason_name(reason));

    // An idle screen is not a walk-away: the warm-up keeps its heater, the
    // probe keeps running and an open question stays open for the next touch.
    if (reason == DeactivateReason::Suspended) {
        return;
    }

    // Answered after the panel left, the question would start a calibration
    // nobody is watching.
    close_tool_confirm();

    // A run in progress is abandoned only when the user walks away from it.
    // Shutdown and hot-reload take the UI out from under a calibration that
    // the printer is still executing; cancelling on those would abort a run
    // nobody asked to stop.
    if (state_ == State::ADJUSTING || state_ == State::PROBING) {
        if (reason == DeactivateReason::NavigateAway && session_external_) {
            // Only the Abort button ends someone else's calibration.
            spdlog::info("[ZOffsetCal] Leaving a calibration this page did not start");
            set_state(State::IDLE);
        } else if (reason == DeactivateReason::NavigateAway) {
            spdlog::info("[ZOffsetCal] Aborting calibration on deactivate");
            send_abort(); // Ends in IDLE, which turns the bed off
        } else {
            spdlog::info("[ZOffsetCal] Leaving calibration running ({})",
                         deactivate_reason_name(reason));
        }
    } else {
        // Safety net: turn off bed if navigating away after completion/error
        turn_off_bed_if_needed();
    }
}

void ZOffsetCalibrationPanel::cleanup() {
    spdlog::debug("[ZOffsetCal] Cleaning up");
    holds_.release();

    // Cancel any pending operation timeout
    operation_guard_.end();

    // Unregister from NavigationManager while overlay_root_ is still valid
    if (overlay_root_) {
        helix::nav::unregister_overlay(overlay_root_);
    }

    // Nullify widget pointers BEFORE resetting observers — any cascading
    // observer callbacks during teardown will see null and bail out.

    manual_probe_active_observer_.reset();
    manual_probe_z_observer_.reset();
    klippy_state_observer_.reset();
    bed_temp_lifetime_.reset();
    bed_temp_observer_.reset();

    OverlayBase::cleanup();
}

void ZOffsetCalibrationPanel::on_ui_destroyed() {
    // The tree is gone: no observer or late result may reach its labels. The
    // run itself lives in state_ and the state subject.
    manual_probe_active_observer_.reset();
    manual_probe_z_observer_.reset();
    language_observer_.reset();
}

// STATE MANAGEMENT

helix::calibration::StageNeeds ZOffsetCalibrationPanel::stage_needs(State state) {
    const bool busy =
        state == State::WARMING || state == State::PROBING || state == State::ADJUSTING;
    return {/*machine_busy=*/busy, /*hands_on=*/state == State::ADJUSTING};
}

void ZOffsetCalibrationPanel::set_state(State new_state) {
    spdlog::debug("[ZOffsetCal] State change: {} -> {}", static_cast<int>(state_),
                  static_cast<int>(new_state));
    const State old_state = state_;
    state_ = new_state;
    holds_.apply(stage_needs(new_state));
    if (new_state == State::ADJUSTING && old_state != State::ADJUSTING) {
        begin_adjust_session(old_state == State::PROBING);
    }
    if (new_state == State::IDLE || new_state == State::COMPLETE || new_state == State::ERROR ||
        new_state == State::CONSOLE_ONLY) {
        latched_strategy_.reset();
        // Every way a run ends lands here, and the panel can stay open afterwards.
        turn_off_bed_if_needed();
    }
    if (new_state == State::REVIEW) {
        // The probing is over; the result page can wait as long as it likes.
        turn_off_bed_if_needed();
    }

    // Manage operation timeout guard based on state transitions
    switch (new_state) {
    case State::WARMING:
        operation_guard_.begin(kWarmingTimeoutMs, [this] {
            set_state(State::ERROR);
            NOTIFY_WARNING(lv_tr("Bed warming timed out"));
        });
        break;
    case State::PROBING:
        operation_guard_.begin(IAdvancedAPI::kProbingTimeoutMs, [this] {
            set_state(State::ERROR);
            NOTIFY_WARNING(lv_tr("Z-offset calibration timed out"));
        });
        break;
    case State::SAVING:
        saving_timeout_extensions_ = 0;
        save_restart_latch_.reset(); // Fresh latch — never inherit a prior save's
        begin_saving_restart_watch();
        arm_saving_timeout();
        break;
    case State::ADJUSTING:
    case State::COMPLETE:
    case State::ERROR:
    case State::IDLE:
    case State::REVIEW:
    case State::CONSOLE_ONLY:
        operation_guard_.end();
        end_saving_restart_watch();
        save_restart_latch_.reset(); // Leaving SAVING — a later save starts clean
        bed_temp_lifetime_.reset();
        bed_temp_observer_.reset(); // Stop watching bed temp when not warming
        break;
    }

    // Update subject - XML bindings handle visibility automatically
    lv_subject_set_int(&cal_state_subject_, static_cast<int>(new_state));
}

void ZOffsetCalibrationPanel::begin_saving_restart_watch() {
    // Watch klippy state for the duration of the save. Two jobs:
    //  1. Latch the restart that SAVE_CONFIG triggers, so the timeout below can
    //     tell "restarting" apart from "hung".
    //  2. Settle the panel when Klipper comes back. The save's RPC is dropped by
    //     notify_klippy_disconnected(), so its success callback often never
    //     fires — without this the panel burns the full extension budget and
    //     then fails a save that actually succeeded.
    klippy_state_observer_ = observe<int>(
        get_printer_state().network_state().get_klippy_state_subject(), this,
        [](ZOffsetCalibrationPanel* self, int state) {
            if (self->state_ != State::SAVING) {
                return; // Stale fire after the save settled
            }

            const bool ready = (static_cast<KlippyState>(state) == KlippyState::READY);
            self->save_restart_latch_.on_klippy_ready(ready);

            if (self->save_restart_latch_.restart_completed()) {
                spdlog::info("[ZOffsetCal] Klipper back READY after the save's restart — "
                             "treating SAVE_CONFIG as succeeded (its RPC was dropped)");

                // Settle on the next tick, NOT here: on_calibration_result() ->
                // set_state() -> end_saving_restart_watch() would reset this very
                // observer from inside its own callback.
                self->lifetime_.defer("ZOffsetCalibrationPanel::settle_after_restart", [self]() {
                    if (self->state_ == State::SAVING) {
                        self->on_calibration_result(true, "");
                    }
                });
            }
        },
        get_printer_state().get_subjects_lifetime());
}

void ZOffsetCalibrationPanel::end_saving_restart_watch() {
    klippy_state_observer_.reset();
}

void ZOffsetCalibrationPanel::arm_saving_timeout() {
    // In a run, SAVING waits on ACCEPT alone, which a scan probe answers late.
    operation_guard_.begin(run_done_ ? IAdvancedAPI::kProbingTimeoutMs : kSavingTimeoutMs, [this] {
        // Fold in the suppression window as a second latch source, in case the
        // klippy observer never saw the dip. Monotonic within this save.
        save_restart_latch_.note_restart_expected(
            EmergencyStopOverlay::instance().is_expected_restart());

        if (helix::ui::should_extend_save_timeout(save_restart_latch_.restart_latched(),
                                                  saving_timeout_extensions_,
                                                  kSavingTimeoutMaxExtensions)) {
            saving_timeout_extensions_++;
            spdlog::info("[ZOffsetCal] Save still pending across an expected Klipper restart — "
                         "extending timeout ({}/{})",
                         saving_timeout_extensions_, kSavingTimeoutMaxExtensions);

            // Re-arm on the next main-thread tick, NOT here: OperationTimeoutGuard::begin()
            // assigns over on_timeout_, which would destroy this very closure mid-call.
            lifetime_.defer("ZOffsetCalibrationPanel::arm_saving_timeout", [this]() {
                if (state_ == State::SAVING) {
                    arm_saving_timeout();
                }
            });
            return;
        }

        set_state(State::ERROR);
        NOTIFY_WARNING(lv_tr("Z-offset calibration timed out"));
    });
}

// GCODE COMMANDS (strategy-aware dispatch)

using helix::zoffset_cal::ReadingPoint;

static zoffset_cal::ApproachInputs approach_inputs(IMoonrakerAPI& api, PrinterState& ps,
                                                   ReadingPoint point, bool all_homed) {
    zoffset_cal::ApproachInputs in;
    in.all_homed = all_homed;
    in.point = point;
    in.gcode_travel = ps.motion_state().get_gcode_axis_bounds();
    in.plate = preset_area(ps.motion_state().get_axis_bounds(), in.gcode_travel,
                           api.hardware().build_volume());
    in.circular_bed = circular_bed_kinematics(api.hardware().kinematics());
    in.probe_offset = api.hardware().probe_xy_offset();
    return in;
}

/// Why this flow refuses on a printer that applies each head's own Z offset at
/// pickup: its result is an absolute offset, which would land on the mounted head.
static std::string refusal_text() {
    if (!get_printer_state().profile_state().z_offset_reapplied_per_head()) {
        return lv_tr("This calibration cannot run on this printer.");
    }
    return lv_tr("Each head keeps its own Z offset on this printer. Use its tool offset "
                 "calibration instead.");
}

bool ZOffsetCalibrationPanel::show_console_only_notice() {
    if (!zoffset_cal::console_calibration_only(run_strategy(), run_probe_type())) {
        return false;
    }
    set_state(State::CONSOLE_ONLY);
    return true;
}

void ZOffsetCalibrationPanel::start_calibration() {
    if (show_console_only_notice()) {
        return;
    }

    // The run's "Before you start" page already had the bed cleared, and the
    // mounted-tool question asks for a clear bed itself: one question either way.
    if (run_done_ || mounted_tool_question_due()) {
        start_once_bed_clear();
        return;
    }
    ensure_bed_clear_then(lifetime_.token(), [this]() { start_once_bed_clear(); });
}

/// Whether a start may go ahead with the tool now on the carriage.
static zoffset_cal::ToolGate mounted_tool_gate(ZOffsetCalibrationStrategy strategy) {
    const auto& hw = get_printer_state().get_discovery();
    // Compared as heads: the reference is a printer tool, and where tools are
    // lanes the mounted lane stands for the head it sits in.
    return zoffset_cal::mounted_reference_gate(strategy, tool_offsets::probe_reference_tool(hw),
                                               ToolState::instance(),
                                               tool_offsets::probe_needs_reference_mounted(hw));
}

/// Shown when the probe reads only with @p reference_tool mounted, and it is not.
static std::string reference_tool_refusal(int reference_tool) {
    const std::string reference = helix::ui::active_head_name_label(
        ToolState::instance().head_identity_for_offset_tool(reference_tool));
    return fmt::format(fmt::runtime(lv_tr("Mount {} first. This printer's probe reads only with "
                                          "that tool.")),
                       reference);
}

bool ZOffsetCalibrationPanel::mounted_tool_question_due() const {
    return mounted_tool_gate(run_strategy()) != zoffset_cal::ToolGate::Proceed;
}

void ZOffsetCalibrationPanel::open_for_run(IMoonrakerAPI* api, int step_index, int step_count,
                                           bool warm_bed, RunDone on_done) {
    set_api(api);
    init_subjects();
    run_done_ = std::move(on_done);
    run_warm_bed_ = warm_bed;
    run_step_index_ = step_index;
    run_step_count_ = step_count;
    lv_subject_set_int(&run_step_count_subject_, step_count);
    lv_subject_set_int(&run_step_current_subject_, step_index);
    set_run_mode(true);
    spdlog::info("[ZOffsetCal] Opened for a guided run{}", warm_bed ? ", warming the bed" : "");
    run_start_pending_ = true;
    show(lv_screen_active());
}

bool ZOffsetCalibrationPanel::wants_warm_bed() const {
    if (run_done_) {
        return run_warm_bed_;
    }
    return lv_subject_get_int(&warm_bed_subject_) == 1;
}

void ZOffsetCalibrationPanel::record_kept_result(std::optional<double> staged) {
    // A guided run records its steps itself, with its own summary.
    if (run_done_ || !api_) {
        return;
    }
    auto& history = helix::calibration::CalibrationHistory::instance();
    // The same values a guided run records: the delta a firmware-managed accept applied, the
    // value ACCEPT staged for SAVE_CONFIG, or the Z position accepted at when none is staged.
    if (run_strategy() == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        const double z = cumulative_z_delta_;
        history.record(*api_, "z_offset", helix::calibration::format_z_offset(z),
                       {{"z_offset", z}});
    } else if (staged) {
        history.record(*api_, "z_offset", helix::calibration::format_z_offset(*staged),
                       {{"z_offset", *staged}});
    } else {
        history.record(*api_, "z_offset",
                       fmt::format(fmt::runtime(lv_tr("Accepted at Z {:.3f} mm")), final_offset_),
                       {{"accepted_z", final_offset_}});
    }
}

void ZOffsetCalibrationPanel::record_kept_result_from_pending() {
    if (run_done_ || !api_) {
        return;
    }
    with_pending_items([this](const nlohmann::json& pending) {
        record_kept_result(helix::calibration::staged_z_offset(pending));
    });
}

void ZOffsetCalibrationPanel::with_pending_items(std::function<void(const nlohmann::json&)> then) {
    if (!api_) {
        then(nlohmann::json());
        return;
    }
    api_->advanced().get_save_config_pending_items(
        lifetime_.bg_cb("ZOffsetCal.pending", then),
        lifetime_.bg_cb("ZOffsetCal.pending_error",
                        [then](const MoonrakerError&) { then(nlohmann::json()); }));
}

void ZOffsetCalibrationPanel::finish_run(RunEnd end) {
    // The run chrome stays until the panel is dismissed, so its slide-out
    // never shows the standalone header.
    auto done = std::move(run_done_);
    run_done_ = nullptr;
    if (done) {
        spdlog::info("[ZOffsetCal] Guided run step {}", end == RunEnd::Accepted ? "accepted"
                                                        : end == RunEnd::Skipped
                                                            ? "skipped"
                                                            : "left unaccepted");
        // A firmware-managed run applied the offset itself; the others report
        // the Z position ACCEPT took, which the run reads the staged value for.
        const auto strategy = run_strategy();
        done(end,
             strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED ? cumulative_z_delta_
                                                                      : final_offset_,
             strategy);
    }
}

void ZOffsetCalibrationPanel::abort_run() {
    run_done_ = nullptr;
    run_start_pending_ = false;
    if (state_ == State::PROBING || state_ == State::ADJUSTING || state_ == State::WARMING) {
        spdlog::info("[ZOffsetCal] Guided run stopped: aborting the calibration");
        send_abort();
    }
    if (is_visible()) {
        helix::nav::go_back();
    } else {
        set_run_mode(false);
    }
}

void ZOffsetCalibrationPanel::set_run_mode(bool on) {
    if (!subjects_initialized_) {
        return;
    }
    lv_subject_set_int(&run_mode_subject_, on ? 1 : 0);
    lv_subject_set_int(&not_run_subject_, on ? 0 : 1);
    render_translated_texts();
}

void ZOffsetCalibrationPanel::render_translated_texts() {
    if (!subjects_initialized_) {
        return;
    }
    const bool run = run_done_ != nullptr;
    set_readout(back_text_subject_, run ? lv_tr("Back") : lv_tr("Abort"));
    if (run) {
        set_readout(run_subtitle_subject_,
                    fmt::format(fmt::runtime(lv_tr("Step {} of {} · needs you")),
                                run_step_index_ + 1, run_step_count_)
                        .c_str());
        set_readout(run_subtitle_short_subject_,
                    fmt::format(fmt::runtime(lv_tr("{}/{} · needs you")), run_step_index_ + 1,
                                run_step_count_)
                        .c_str());
    }
    if (state_ == State::ADJUSTING && session_start_microns_) {
        refresh_guide();
    }
}

void ZOffsetCalibrationPanel::handle_continue_clicked() {
    finish_run(state_ == State::COMPLETE ? RunEnd::Accepted : RunEnd::Left);
    helix::nav::go_back();
}

void ZOffsetCalibrationPanel::on_dismissed() {
    // Leaving a run's Z offset without accepting or skipping: the run asks.
    finish_run(RunEnd::Left);
    set_run_mode(false);
}

void ZOffsetCalibrationPanel::start_once_bed_clear() {
    if (!api_) {
        spdlog::error("[ZOffsetCal] No IMoonrakerAPI");
        on_calibration_result(false, lv_tr("No printer connection"));
        return;
    }

    // The Start button greys for this too, but a job can begin while a question is open.
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        spdlog::warn("[ZOffsetCal] Refusing to start: a print holds the machine");
        on_calibration_result(false, lv_tr("A print is already running."));
        return;
    }

    if (get_printer_state().profile_state().z_offset_cal_refused()) {
        spdlog::warn("[ZOffsetCal] Refusing to start: a calibrated offset would not hold on this "
                     "printer");
        on_calibration_result(false, refusal_text());
        return;
    }

    if (tool_confirm_pending_) {
        return; // the mounted-tool question is already on screen
    }

    // A tool changer's probe offset can belong to one tool. Asking or refusing
    // rather than mounting it keeps a calibration entry from starting a tool change.
    const auto gate = mounted_tool_gate(run_strategy());
    if (gate == zoffset_cal::ToolGate::Proceed) {
        begin_calibration();
        return;
    }
    const auto reference = tool_offsets::probe_reference_tool(get_printer_state().get_discovery());
    if (gate == zoffset_cal::ToolGate::Refuse) {
        spdlog::warn("[ZOffsetCal] Refusing to start: the probe reads only with tool {} mounted",
                     *reference);
        on_calibration_result(false, reference_tool_refusal(*reference));
        return;
    }
    confirm_tool_then_start(*reference, ToolState::instance().active_tool_index());
}

void ZOffsetCalibrationPanel::confirm_tool_then_start(int reference_tool, int active_tool) {
    const auto& tools = ToolState::instance();
    const std::string reference =
        helix::ui::active_head_name_label(tools.head_identity_for_offset_tool(reference_tool));
    std::string message =
        active_tool >= 0
            ? fmt::format(fmt::runtime(lv_tr("{0} is mounted. With one shared probe, calibrate "
                                             "with {1}. Continue with {0}?")),
                          helix::ui::active_head_name_label_for_tool(active_tool), reference)
            : fmt::format(fmt::runtime(lv_tr("No tool is known to be mounted. With one shared "
                                             "probe, calibrate with {}. Continue anyway?")),
                          reference);
    if (!run_done_) {
        message += " ";
        message += lv_tr("Clear the bed first.");
    }
    spdlog::info("[ZOffsetCal] Tool {} mounted, probe reference is {}: asking first", active_tool,
                 reference);

    tool_confirm_pending_ = true;
    helix::ui::ConfirmOptions opts;
    auto declined = [this]() {
        tool_confirm_pending_ = false;
        tool_confirm_dialog_ = nullptr;
        leave_run_unaccepted();
    };
    opts.on_cancel = declined;
    opts.on_dismiss = declined;
    opts.owner_token = lifetime_.token();
    tool_confirm_dialog_ = helix::ui::modal_confirm(
        lv_tr("Calibrate with this tool?"), message.c_str(), ModalSeverity::Warning,
        lv_tr("Continue"),
        [this]() {
            tool_confirm_pending_ = false;
            tool_confirm_dialog_ = nullptr;
            // The question asked for a clear bed, so nothing asks again.
            mark_bed_cleared();
            if (!can_begin_now()) {
                spdlog::info("[ZOffsetCal] Mounted-tool question answered too late, not starting");
                return;
            }
            begin_calibration();
        },
        opts);
    if (!tool_confirm_dialog_) {
        // Nothing to answer: leave Start usable rather than latched shut.
        tool_confirm_pending_ = false;
        spdlog::warn("[ZOffsetCal] Mounted-tool question could not be shown");
    }
}

bool ZOffsetCalibrationPanel::can_begin_now() const {
    PrinterState& ps = get_printer_state();
    lv_subject_t* klippy = ps.network_state().get_klippy_state_subject();
    return api_ && is_visible() && state_ == State::IDLE &&
           !job_holds_machine(ps.print_state().get_print_lifecycle()) && klippy &&
           lv_subject_get_int(klippy) == static_cast<int>(KlippyState::READY) &&
           !ps.profile_state().z_offset_cal_refused();
}

void ZOffsetCalibrationPanel::close_tool_confirm() {
    lv_obj_t* dialog = tool_confirm_dialog_;
    tool_confirm_dialog_ = nullptr;
    tool_confirm_pending_ = false;
    if (dialog) {
        Modal::hide(dialog);
    }
}

void ZOffsetCalibrationPanel::begin_calibration() {
    if (wants_warm_bed()) {
        const int temp = zoffset_cal::warm_bed_target_c();
        warm_bed_target_deci_ =
            helix::temperature_rules::degrees_to_deci(temp); // Convert °C to decidegrees

        // Send non-blocking M140 to start heating
        char cmd[32];
        snprintf(cmd, sizeof(cmd), "M140 S%d", temp);
        spdlog::info("[ZOffsetCal] Warming bed to {}°C for calibration", temp);
        // Heat already there is someone's, and only this panel's normal endings clear
        // it. A bed an earlier run still owes an off for is this panel's own.
        const bool bed_was_off =
            lv_subject_get_int(get_printer_state().temperature_state().get_bed_target_subject()) ==
                0 ||
            heat_.owes_off("heater_bed");
        heat_.own("heater_bed", temp, bed_was_off);

        auto tok = lifetime_.token();
        api_->execute_gcode(
            cmd, []() { spdlog::debug("[ZOffsetCal] M140 sent, bed heating"); },
            [this, tok](const MoonrakerError& err) {
                // No bg-thread tok.expired() — tok.defer() gates on the main thread (L081).
                spdlog::error("[ZOffsetCal] Failed to start bed heating: {}", err.message);
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(bed_heat)", [this]() {
                    on_calibration_result(false, lv_tr("Failed to start bed heating"));
                });
            });

        // Enter WARMING state and observe bed temperature
        set_state(State::WARMING);

        PrinterState& ps = get_printer_state();
        bed_temp_observer_ = observe<int>(
            ps.temperature_state().get_bed_temp_subject(bed_temp_lifetime_), this,
            [](ZOffsetCalibrationPanel* self, int temp_deci) {
                if (self->state_ != State::WARMING)
                    return;

                spdlog::trace(
                    "[ZOffsetCal] Bed temp: {}.{}°C (target: {}°C)", temp_deci / 10, temp_deci % 10,
                    helix::temperature_rules::deci_to_degrees(self->warm_bed_target_deci_));

                if (temp_deci >= self->warm_bed_target_deci_) {
                    spdlog::info("[ZOffsetCal] Bed reached target temperature, proceeding");
                    self->bed_temp_observer_.reset();
                    self->begin_probe_sequence();
                }
            },
            bed_temp_lifetime_);
    } else {
        // No warming, go straight to probing
        begin_probe_sequence();
    }
}

int helix::zoffset_cal::warm_bed_target_c() {
    const Config* cfg = Config::get_instance();
    return cfg ? cfg->get<int>("/calibration/warm_bed_temp", kDefaultWarmBedTemp)
               : kDefaultWarmBedTemp;
}

namespace {
/// What of @p pending_items is staged in the Z offset's own sections.
std::string z_offset_sections(const nlohmann::json& pending_items) {
    nlohmann::json own = nlohmann::json::object();
    if (pending_items.is_object()) {
        for (const auto& [name, body] : pending_items.items()) {
            if (helix::calibration::is_z_offset_section(name)) {
                own[name] = body;
            }
        }
    }
    return own.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}
} // namespace

void ZOffsetCalibrationPanel::take_over_session() {
    session_external_ = true;
    staged_before_.reset();
    if (!api_) {
        return;
    }
    api_->advanced().get_save_config_pending_items(
        lifetime_.bg_cb("ZOffsetCal.staged_before",
                        [this](const nlohmann::json& pending) {
                            if (pending.is_object()) {
                                staged_before_ = z_offset_sections(pending);
                            }
                        }),
        [](const MoonrakerError& err) {
            spdlog::debug("[ZOffsetCal] Staged Z offset unread: {}", err.message);
        });
}

bool ZOffsetCalibrationPanel::accept_staged_nothing(const nlohmann::json& pending) {
    if (!session_external_) {
        return false;
    }
    const auto facts = helix::calibration::staged_result_facts(
        get_printer_state().get_discovery(), pending, [](const std::string& section) {
            return helix::calibration::is_z_offset_section(section);
        });
    // With what was staged before unread, an older result cannot be told from a new one.
    // An eddy calibration stages a table and no offset, so the sections are compared whole.
    if (facts.own_staged && staged_before_ && z_offset_sections(pending) != *staged_before_) {
        return false;
    }
    spdlog::info("[ZOffsetCal] Accept staged no new Z offset, back to the probe");
    lv_subject_set_int(&accepting_subject_, 0);
    // A bed mesh starts its next point inside the same ACCEPT. Where its status is
    // not in yet, the idle page takes the probe up when it arrives.
    if (!manual_probe_session_open()) {
        set_state(State::IDLE);
        return true;
    }
    latch_run_strategy();
    set_state(State::ADJUSTING);
    session_external_ = true;
    update_z_position(
        lv_subject_get_int(
            get_printer_state().calibration_state().get_manual_probe_z_position_subject()) /
        1000.0f);
    return true;
}

bool ZOffsetCalibrationPanel::accept_suits_any_probe() const {
    return resolve_run_strategy() != ZOffsetCalibrationStrategy::FIRMWARE_MANAGED;
}

ZOffsetCalibrationStrategy ZOffsetCalibrationPanel::run_strategy() const {
    return latched_strategy_ ? *latched_strategy_ : resolve_run_strategy();
}

void ZOffsetCalibrationPanel::latch_run_strategy() {
    latched_strategy_ = resolve_run_strategy();
}

helix::sensors::ProbeSensorType ZOffsetCalibrationPanel::run_probe_type() const {
    using helix::sensors::ProbeSensorType;
    const auto& probes = helix::sensors::ProbeSensorManager::instance();
    if (const auto probe = probes.active_probe()) {
        return probe->type;
    }
    const auto all = probes.get_sensors();
    const bool eddy_ng = std::any_of(all.begin(), all.end(), [](const auto& probe) {
        return probe.type == ProbeSensorType::EDDY_NG;
    });
    return eddy_ng ? ProbeSensorType::EDDY_NG : ProbeSensorType::STANDARD;
}

ZOffsetCalibrationStrategy ZOffsetCalibrationPanel::resolve_run_strategy() const {
    return zoffset_cal::run_strategy(
        get_printer_state().profile_state().z_offset_calibration_strategy(), run_probe_type());
}

zoffset_cal::CalibrationCommand ZOffsetCalibrationPanel::run_calibration_command() const {
    const auto probe = helix::sensors::ProbeSensorManager::instance().active_probe();
    return zoffset_cal::calibration_command(run_strategy(), run_probe_type(),
                                            probe ? std::string_view(probe->sensor_name)
                                                  : std::string_view());
}

void ZOffsetCalibrationPanel::begin_probe_sequence() {
    latch_run_strategy();
    // Discovery can finish while the bed warms.
    if (show_console_only_notice()) {
        return;
    }
    set_state(State::PROBING);

    PrinterState& ps = get_printer_state();
    const auto strategy = run_strategy();

    // Check homing state (shared across all strategies)
    const bool all_homed = helix::toolhead_is_homed(ps);

    if (strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        // Manual Z calibrate: home, move over the plate centre, lower to Z0.1
        cumulative_z_delta_ = 0.0f;
        estimate_source_ = ztape::EstimateSource::None;

        const auto approach = zoffset_cal::calibration_approach(
            approach_inputs(*api_, ps, ReadingPoint::Nozzle, all_homed));
        if (!approach.nozzle) {
            // Lowering to Z0.1 at a guessed XY can put the nozzle off the plate.
            spdlog::warn(
                "[ZOffsetCal] Plate bounds unknown, not starting gcode_offset calibration");
            on_calibration_result(false, lv_tr("Bed size unknown"));
            return;
        }
        // The accepted offset is the jog from Z0.1. A printer whose Z=0 after homing
        // is not at the bed defines this macro to put it there first.
        std::string gcode = approach.gcode;
        if (api_->hardware().has_macro("_ZOFFSET_CAL_PREPARE")) {
            // G90 again: a macro that ends in G91 would make the lowering relative.
            gcode += "_ZOFFSET_CAL_PREPARE\nG90\n";
        }
        gcode += "G1 Z0.1 F300";
        // The accept sets the offset absolutely, so the paper test must run
        // with nothing under it where a leftover live offset would be dropped.
        restore_offset_on_abort_mm_.reset();
        if (const std::string reset = helix::zoffset::calibration_reset_gcode(api_->hardware());
            !reset.empty()) {
            gcode = reset + "\n" + gcode;
            restore_offset_on_abort_mm_ =
                lv_subject_get_int(ps.motion_state().get_gcode_z_offset_subject()) / 1000.0;
        }

        spdlog::info("[ZOffsetCal] Starting gcode_offset calibration (center={:.1f},{:.1f})",
                     *approach.nozzle->x, *approach.nozzle->y);

        auto tok = lifetime_.token();
        api_->execute_gcode(
            gcode,
            [this, tok]() {
                // No bg-thread tok.expired() — tok.defer() gates on the main thread (L081).
                spdlog::info("[ZOffsetCal] Moved to center at Z0.1, ready for adjustment");
                tok.defer("ZOffsetCalibrationPanel::set_state(ADJUSTING)", [this]() {
                    set_state(State::ADJUSTING);
                    update_z_position(0.1f);
                });
            },
            [this, tok](const MoonrakerError& err) {
                // No bg-thread tok.expired() — tok.defer()/NOTIFY_* gate on the main thread (L081).
                if (err.type == MoonrakerErrorType::TIMEOUT ||
                    err.type == MoonrakerErrorType::CONNECTION_LOST) {
                    spdlog::warn("[ZOffsetCal] Move to position lost to the transport (may still "
                                 "be running)");
                    NOTIFY_WARNING(lv_tr("Calibration move may still be running — printer "
                                         "connection was interrupted"));
                } else {
                    spdlog::error("[ZOffsetCal] Failed to move to position: {}", err.message);
                    tok.defer("ZOffsetCalibrationPanel::on_calibration_result(move_fail)",
                              [this]() {
                                  on_calibration_result(
                                      false, lv_tr("Failed to move to calibration position"));
                              });
                }
            },
            IAdvancedAPI::kProbingTimeoutMs);
    } else {
        // Probe calibrate or endstop strategy
        if (!all_homed) {
            // Diagnostic-only re-fetch — all_homed above already decided the branch.
            const char* homed_dbg =
                lv_subject_get_string(ps.motion_state().get_homed_axes_subject());
            spdlog::info("[ZOffsetCal] Axes not homed (homed_axes='{}'), homing first",
                         homed_dbg ? homed_dbg : "");
        }

        const auto command = run_calibration_command();
        const std::string& calibrate_cmd = command.gcode;
        estimate_source_ = ztape::estimate_source_for(calibrate_cmd);

        // Every calibrate command reads at the current XY, so the head goes
        // over the plate centre even when nothing needed homing.
        const auto approach =
            zoffset_cal::calibration_approach(approach_inputs(*api_, ps, command.point, all_homed));
        if (approach.nozzle) {
            spdlog::info("[ZOffsetCal] Calibration start position X{:.1f} Y{:.1f}",
                         *approach.nozzle->x, *approach.nozzle->y);
        } else {
            spdlog::warn("[ZOffsetCal] Plate bounds unknown, calibrating at the current position");
        }
        std::string gcode = approach.gcode;
        // Prepare the probe after the approach, immediately before the calibrate command.
        const uint32_t prep_timeout_ms = helix::probe_prep::append_preparation(
            gcode, helix::probe_prep::Operation::ZOffsetCalibrate, calibrate_cmd);
        gcode += calibrate_cmd;

        spdlog::info("[ZOffsetCal] Starting {} (strategy={})", calibrate_cmd,
                     strategy == ZOffsetCalibrationStrategy::ENDSTOP ? "endstop"
                                                                     : "probe_calibrate");

        auto tok = lifetime_.token();
        api_->execute_gcode(
            gcode,
            [calibrate_cmd]() {
                spdlog::info("[ZOffsetCal] {} sent, waiting for manual_probe", calibrate_cmd);
                // State transition to ADJUSTING happens via manual_probe_active observer
            },
            [this, tok](const MoonrakerError& err) {
                // No bg-thread tok.expired() — tok.defer()/NOTIFY_* gate on the main thread (L081).
                if (err.type == MoonrakerErrorType::TIMEOUT ||
                    err.type == MoonrakerErrorType::CONNECTION_LOST) {
                    spdlog::warn("[ZOffsetCal] Calibration response lost to the transport (may "
                                 "still be running)");
                    NOTIFY_WARNING(lv_tr("Calibration may still be running — printer connection "
                                         "was interrupted"));
                } else {
                    spdlog::error("[ZOffsetCal] Failed to start calibration: {}", err.message);
                    tok.defer("ZOffsetCalibrationPanel::on_calibration_result(cal_fail)", [this]() {
                        on_calibration_result(false, lv_tr("Failed to start Z offset calibration"));
                    });
                }
            },
            IAdvancedAPI::kProbingTimeoutMs + prep_timeout_ms);
    }
}

void ZOffsetCalibrationPanel::adjust_z(float delta) {
    if (!api_)
        return;

    // A print can start elsewhere while the paper test waits for the user.
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        helix::ui::notify_ams_error(AmsErrorHelper::busy_with_print());
        return;
    }

    const auto strategy = run_strategy();

    if (strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        // Direct G1 move using relative positioning
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "G91\nG1 Z%.3f F300\nG90", delta);

        api_->execute_gcode(
            cmd,
            [this, delta, token = lifetime_.token()]() {
                // No bg-thread token.expired() — token.defer() gates on the main thread (L081).
                token.defer("ZOffsetCalibrationPanel::adjust_z(update)", [this, delta]() {
                    cumulative_z_delta_ += delta;
                    update_z_position(0.1f + cumulative_z_delta_);
                    spdlog::debug("[ZOffsetCal] G1 Z adjust: delta={:.3f}, cumulative={:.3f}",
                                  delta, cumulative_z_delta_);
                });
            },
            // Log-only error handler: nothing here reaches the user, so the
            // report belongs to GcodeErrorRouter's `!!` broadcast rather than
            // to this callback (include/rpc_error_policy.h).
            [](const MoonrakerError& err) {
                spdlog::warn("[ZOffsetCal] Z adjust failed: {}", err.message);
            },
            /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
            /*caller_surfaces_errors=*/false);
    } else {
        // TESTZ for probe_calibrate/endstop strategies
        char cmd[64];
        snprintf(cmd, sizeof(cmd), "TESTZ Z=%.3f", delta);
        spdlog::debug("[ZOffsetCal] Sending: {}", cmd);

        api_->execute_gcode(
            cmd, []() { spdlog::debug("[ZOffsetCal] TESTZ sent"); },
            [](const MoonrakerError& err) {
                spdlog::warn("[ZOffsetCal] TESTZ failed: {}", err.message);
            },
            /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
            /*caller_surfaces_errors=*/false);
        // Z position display is updated by the manual_probe_z_position observer
    }
}

void ZOffsetCalibrationPanel::send_accept() {
    if (!api_)
        return;

    // Reachable without Start: a manual probe already running at connect opens
    // this panel in ADJUSTING. Its result would land on the mounted head.
    if (get_printer_state().profile_state().z_offset_cal_refused()) {
        spdlog::warn("[ZOffsetCal] Refusing to accept: a calibrated offset would not hold on this "
                     "printer");
        on_calibration_result(false, refusal_text());
        return;
    }

    const auto strategy = run_strategy();
    final_offset_ = current_z_;
    // A probe taken over is complete only once its ACCEPT proves to have staged a result.
    if (!session_external_ || strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        on_calibration_result(true, "");
    }

    // FIRMWARE_MANAGED ignores the Z-offset save setting on purpose: the
    // firmware persists the offset itself, so there is no save to withhold.
    if (strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        // Apply cumulative delta as gcode Z offset
        set_state(State::SAVING);
        restore_offset_on_abort_mm_.reset();
        // ZMOD persists this as `z - _TEST_POINT.temp_z_offset`, and through
        // 1.7.2 that variable survived END_PRINT/CANCEL_PRINT - calibration
        // typically follows a print, so without clearing it first the accepted
        // value is stored minus the last print's probe delta
        // (ghzserg/zmod#699; fixed upstream after 1.7.2, where the clear
        // becomes a no-op).
        // Calibration is an idle activity; the print gate still holds in case
        // an accept ever fires under a running print, where the subtraction
        // excludes the live transient and is correct.
        const std::string cmd = helix::zoffset::firmware_managed_offset_gcode(
            cumulative_z_delta_, get_printer_state().get_discovery(),
            lv_subject_get_int(get_printer_state().print_state().get_print_active_subject()) != 0,
            get_printer_state().get_persisted_z_offset_microns().has_value());
        spdlog::info("[ZOffsetCal] Applying gcode_offset: {}", cmd);

        auto tok = lifetime_.token();
        api_->execute_gcode(
            cmd,
            [this, tok]() {
                // No bg-thread tok.expired() — tok.defer() gates on the main thread (L081).
                spdlog::info("[ZOffsetCal] SET_GCODE_OFFSET applied — firmware/macros handle save");
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(gcode_offset_ok)",
                          [this]() {
                              record_kept_result(std::nullopt);
                              on_calibration_result(true, "");
                          });
            },
            [this, tok](const MoonrakerError& err) {
                // No bg-thread tok.expired() — tok.defer() gates on the main thread (L081).
                spdlog::error("[ZOffsetCal] SET_GCODE_OFFSET failed: {}", err.message);
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(gcode_fail)", [this]() {
                    on_calibration_result(false, lv_tr("Failed to set Z-offset"));
                });
            });
    } else if (run_done_ || !helix::zoffset::save_enabled()) {
        // Saving is off for this printer, or a guided run saves everything at its
        // end: ACCEPT stages the result for Klipper's next SAVE_CONFIG and nothing
        // here sends one. The complete state says so.
        spdlog::info("[ZOffsetCal] Sending ACCEPT without saving ({})",
                     run_done_ ? "guided run" : "Z-offset saving is off");
        if (run_done_ || session_external_) {
            // Nothing is complete until ACCEPT has answered.
            set_state(State::SAVING);
        }
        auto tok = lifetime_.token();
        api_->execute_gcode(
            "ACCEPT",
            [this, tok]() {
                tok.defer(
                    "ZOffsetCalibrationPanel::on_calibration_result(accept_nosave_ok)", [this]() {
                        if (!session_external_) {
                            record_kept_result_from_pending();
                            on_calibration_result(true, "");
                            return;
                        }
                        with_pending_items([this](const nlohmann::json& pending) {
                            if (!accept_staged_nothing(pending)) {
                                record_kept_result(helix::calibration::staged_z_offset(pending));
                                on_calibration_result(true, "");
                            }
                        });
                    });
            },
            [this, tok](const MoonrakerError& err) {
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(accept_nosave_fail)",
                          [this, err]() {
                              on_calibration_result(
                                  false, fmt::format(fmt::runtime(lv_tr("ACCEPT failed: {}")),
                                                     err.localized_message()));
                          });
            },
            kAcceptTimeoutMs);
    } else {
        // Probe/endstop: ACCEPT stages the result, then the result page asks
        // whether to save it now, keep it staged or drop it.
        spdlog::info("[ZOffsetCal] Sending ACCEPT");
        set_state(State::SAVING);
        lv_subject_set_int(&accepting_subject_, 1);

        // A scan probe's ACCEPT answers only after its post-test sweep, so it
        // waits as long as a probe does.
        auto accept_token = lifetime_.token();
        api_->execute_gcode(
            "ACCEPT",
            [this, accept_token]() {
                spdlog::info("[ZOffsetCal] ACCEPT success, asking whether to save");
                accept_token.defer("ZOffsetCalibrationPanel::show_review",
                                   [this]() { show_review(); });
            },
            [this, token = lifetime_.token()](const MoonrakerError& err) {
                // No bg-thread token.expired() — token.defer() gates on the main thread (L081).
                token.defer("ZOffsetCalibrationPanel::on_calibration_result(accept_fail)",
                            [this, err]() {
                                on_calibration_result(
                                    false, fmt::format(fmt::runtime(lv_tr("ACCEPT failed: {}")),
                                                       err.localized_message()));
                            });
            },
            kAcceptTimeoutMs);
    }
}

void ZOffsetCalibrationPanel::send_session_abort() {
    if (!api_) {
        return;
    }
    spdlog::info("[ZOffsetCal] Sending ABORT");
    api_->execute_gcode(
        "ABORT", []() { spdlog::info("[ZOffsetCal] ABORT sent, manual probe session closed"); },
        [](const MoonrakerError& err) {
            spdlog::warn("[ZOffsetCal] ABORT failed: {}", err.message);
        },
        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

bool ZOffsetCalibrationPanel::manual_probe_session_open() {
    return lv_subject_get_int(
               get_printer_state().calibration_state().get_manual_probe_active_subject()) != 0;
}

void ZOffsetCalibrationPanel::abort_session_if_open() {
    if (api_ && manual_probe_session_open()) {
        send_session_abort();
    }
}

void ZOffsetCalibrationPanel::send_abort() {
    if (!api_)
        return;

    // If warming, just cancel heating — no calibration gcode was sent yet
    if (state_ == State::WARMING) {
        spdlog::info("[ZOffsetCal] Aborting during bed warming");
        set_state(State::IDLE);
        return;
    }

    const auto strategy = run_strategy();

    if (strategy == ZOffsetCalibrationStrategy::FIRMWARE_MANAGED) {
        // Retract nozzle without applying any offset, and put back the live
        // offset the start's reset cleared.
        std::string gcode = "G90\nG1 Z5 F1000";
        if (restore_offset_on_abort_mm_) {
            gcode +=
                fmt::format("\nSET_GCODE_OFFSET Z={:.3f} MOVE=0", *restore_offset_on_abort_mm_);
            restore_offset_on_abort_mm_.reset();
        }
        spdlog::info("[ZOffsetCal] Aborting gcode_offset mode, retracting");
        api_->execute_gcode(
            gcode, []() { spdlog::info("[ZOffsetCal] Retracted after abort"); },
            // Log-only handlers on both abort paths — see adjust_z().
            [](const MoonrakerError& err) {
                spdlog::warn("[ZOffsetCal] Retract failed: {}", err.message);
            },
            /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
            /*caller_surfaces_errors=*/false);
    } else {
        // Mid-run: the manual probe session is ours to close.
        send_session_abort();
    }

    set_state(State::IDLE);
}

// EVENT HANDLERS

void ZOffsetCalibrationPanel::handle_start_clicked() {
    spdlog::debug("[ZOffsetCal] Start clicked");
    start_calibration(); // Enters WARMING or PROBING depending on warm bed toggle
}

void ZOffsetCalibrationPanel::handle_z_adjust(float delta) {
    if (state_ != State::ADJUSTING)
        return;
    adjust_z(delta);
}

void ZOffsetCalibrationPanel::handle_step_pick(int index) {
    if (index < 0 || index >= ztape::kStepCount || !subjects_initialized_) {
        return;
    }
    select_step(index);
}

void ZOffsetCalibrationPanel::select_step(int index) {
    lv_subject_set_int(&step_subject_, index);
    lv_subject_set_int(&step_microns_subject_, ztape::step_microns(index));
}

void ZOffsetCalibrationPanel::handle_nudge(int direction) {
    const int index =
        subjects_initialized_ ? lv_subject_get_int(&step_subject_) : ztape::kDefaultStepIndex;
    handle_z_adjust(direction * ztape::step_microns(index) / 1000.0f);
}

void ZOffsetCalibrationPanel::handle_back_clicked() {
    // In a run, Back leaves the step unaccepted (closing aborts the probe);
    // on its own the panel stays open, back at its start.
    if (run_done_) {
        helix::nav::go_back();
        return;
    }
    handle_abort_clicked();
}

void ZOffsetCalibrationPanel::handle_skip_clicked() {
    // An explicit skip: the run moves on without asking (closing aborts the probe).
    finish_run(RunEnd::Skipped);
    helix::nav::go_back();
}

void ZOffsetCalibrationPanel::begin_adjust_session(bool from_probe) {
    session_start_microns_.reset();
    session_from_probe_ = from_probe;
    session_external_ = false;
    if (subjects_initialized_) {
        select_step(ztape::kDefaultStepIndex);
        lv_subject_set_int(&estimate_subject_, ztape::kNoEstimate);
    }
}

void ZOffsetCalibrationPanel::refresh_guide() {
    if (!subjects_initialized_) {
        return;
    }
    const int z = static_cast<int>(std::lround(current_z_ * 1000.0f));
    if (!session_start_microns_) {
        session_start_microns_ = z;
        // Only a probe this panel started puts the nozzle where the estimate
        // assumes; a session taken over mid-way has moved since.
        const auto source = session_from_probe_ ? estimate_source_ : ztape::EstimateSource::None;
        const int estimate = ztape::expected_drag_microns(
            source, session_start_microns_, get_printer_state().get_configured_z_offset_microns());
        lv_subject_set_int(&estimate_subject_, estimate);
        spdlog::debug("[ZOffsetCal] Adjusting from Z {} um, estimated drag point {}", z,
                      estimate == ztape::kNoEstimate ? std::string("none")
                                                     : std::to_string(estimate) + " um");
    }
    const int estimate = lv_subject_get_int(&estimate_subject_);
    const auto full = ztape::guide(z, estimate, *session_start_microns_, false);
    const auto brief = ztape::guide(z, estimate, *session_start_microns_, true);
    set_readout(guide_text_subject_, full.text.c_str());
    set_readout(guide_short_subject_, brief.text.c_str());
    lv_subject_set_int(&guide_tone_subject_, static_cast<int>(full.tone));
}

void ZOffsetCalibrationPanel::handle_accept_clicked() {
    spdlog::debug("[ZOffsetCal] Accept clicked");
    send_accept();
}

void ZOffsetCalibrationPanel::handle_abort_clicked() {
    spdlog::debug("[ZOffsetCal] Abort clicked");
    send_abort();
    leave_run_unaccepted();
}

void ZOffsetCalibrationPanel::leave_run_unaccepted() {
    // A run has no intro to fall back to: the panel closes and the run asks
    // whether to go on without a Z offset (on_dismissed()).
    if (run_done_ && is_visible()) {
        helix::nav::go_back();
    }
}

void ZOffsetCalibrationPanel::show_review() {
    const std::string before = lv_subject_get_string(&saved_text_subject_);
    const std::string position =
        fmt::format(fmt::runtime(lv_tr("Accepted Z Position: {:.3f}")), final_offset_);
    const auto publish = [this, before, position](const nlohmann::json& pending) {
        if (accept_staged_nothing(pending)) {
            return;
        }
        lv_subject_set_int(&accepting_subject_, 0);
        const auto staged = helix::calibration::staged_z_offset(pending);
        staged_z_ = staged;
        const auto facts = helix::calibration::staged_result_facts(
            get_printer_state().get_discovery(), pending, [](const std::string& section) {
                return helix::calibration::is_z_offset_section(section);
            });
        const std::string after =
            staged ? helix::calibration::format_z_offset(*staged) : std::string();
        result_view_.publish(lv_tr("Z offset found"), position,
                             {{lv_tr("Z offset"), before, after}},
                             helix::calibration::result_choices(facts));
        set_state(State::REVIEW);
    };
    with_pending_items(publish);
}

void ZOffsetCalibrationPanel::handle_result_save() {
    if (state_ != State::REVIEW || !api_ || helix::calibration::refuse_result_restart()) {
        return;
    }
    spdlog::info("[ZOffsetCal] Result: Save to Config");
    set_state(State::SAVING);
    // A restart while the page was up drops what ACCEPT staged: then the save
    // would write nothing of it, and "saved" would be false.
    const auto save_if_staged = [this](const nlohmann::json& pending) {
        if (zoffset_cal::stages_unreadable_z_offset(pending)) {
            spdlog::warn("[ZOffsetCal] A z_offset is staged for Eddy NG; not saving");
            on_calibration_result(false, lv_tr("Not saved: Eddy NG cannot read this result, and "
                                               "Klipper would not start with it. Restart Klipper "
                                               "to drop it."));
            return;
        }
        const auto facts = helix::calibration::staged_result_facts(
            get_printer_state().get_discovery(), pending, [](const std::string& section) {
                return helix::calibration::is_z_offset_section(section);
            });
        if (!facts.own_staged) {
            spdlog::warn("[ZOffsetCal] The staged result is gone; nothing to save");
            on_calibration_result(false, lv_tr("The result is gone: Klipper restarted before it "
                                               "was saved. Run the calibration again."));
            return;
        }
        save_staged_result();
    };
    api_->advanced().get_save_config_pending_items(
        lifetime_.bg_cb("ZOffsetCal.save_pending", save_if_staged),
        lifetime_.bg_cb("ZOffsetCal.save_pending_error", [save_if_staged](const MoonrakerError&) {
            save_if_staged(nlohmann::json());
        }));
}

void ZOffsetCalibrationPanel::save_staged_result() {
    auto token = lifetime_.token();
    helix::zoffset::save_accepted_calibration(
        api_, save_config_watch_, run_strategy(), helix::SharedCallback<void()>([this, token]() {
            token.defer("ZOffsetCalibrationPanel::on_calibration_result(save_ok)", [this]() {
                record_kept_result(staged_z_);
                on_calibration_result(true, "");
            });
        }),
        helix::SharedCallback<void(const std::string&)>([this, token](const std::string& error) {
            token.defer("ZOffsetCalibrationPanel::on_calibration_result(save_fail)",
                        [this, error]() { on_calibration_result(false, error); });
        }),
        &get_printer_state());
}

void ZOffsetCalibrationPanel::handle_result_keep() {
    if (state_ != State::REVIEW) {
        return;
    }
    // ACCEPT staged it: Klipper keeps it until a save or a restart; nothing to send.
    spdlog::info("[ZOffsetCal] Result: Keep for Now");
    record_kept_result(staged_z_);
    set_state(State::IDLE);
    helix::nav::go_back();
}

void ZOffsetCalibrationPanel::handle_result_discard() {
    if (state_ != State::REVIEW || helix::calibration::refuse_result_restart()) {
        return;
    }
    const bool drop =
        result_view_.choices().discard == helix::calibration::DiscardMeaning::RestartDropsIt;
    spdlog::info("[ZOffsetCal] Result: Discard (restart={})", drop);
    set_state(State::IDLE);
    if (drop && api_) {
        // A restart drops what ACCEPT staged: the guided run's discard.
        discarder_ = std::make_unique<helix::calibration::MoonrakerRunFinisher>(*api_);
        discarder_->discard_all(
            []() {},
            [](const std::string& err) {
                NOTIFY_ERROR("{}", fmt::format(fmt::runtime(lv_tr("Discard failed: {}")), err));
            });
    }
}

void ZOffsetCalibrationPanel::handle_done_clicked() {
    spdlog::debug("[ZOffsetCal] Done clicked");
    set_state(State::IDLE);
    helix::nav::go_back();
}

void ZOffsetCalibrationPanel::handle_retry_clicked() {
    spdlog::debug("[ZOffsetCal] Retry clicked");
    abort_session_if_open();
    set_state(State::IDLE);
    // A run has no intro to return to: Retry starts over at once.
    if (run_done_) {
        start_calibration();
    }
}

void ZOffsetCalibrationPanel::handle_warm_bed_toggled() {
    int current = lv_subject_get_int(&warm_bed_subject_);
    int toggled = current ? 0 : 1;
    lv_subject_set_int(&warm_bed_subject_, toggled);
    spdlog::info("[ZOffsetCal] Warm bed toggled: {}", toggled ? "on" : "off");
}

void ZOffsetCalibrationPanel::turn_off_bed_if_needed() {
    if (!api_) {
        return;
    }
    heat_.turn_off();
}

void ZOffsetCalibrationPanel::send_bed_off() {
    if (!api_) {
        return;
    }
    api_->execute_gcode(
        "M140 S0", []() { spdlog::debug("[ZOffsetCal] Bed heater off"); },
        // Log-only handler — see adjust_z().
        [](const MoonrakerError& err) {
            spdlog::warn("[ZOffsetCal] Failed to turn off bed: {}", err.message);
        },
        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

void ZOffsetCalibrationPanel::before_disconnect() {
    // A warm-up reaching its target now would start homing on a printer being left.
    if (state_ == State::WARMING) {
        set_state(State::IDLE);
    }
    heat_.before_disconnect();
}

// PUBLIC METHODS

void ZOffsetCalibrationPanel::update_z_position(float z_position) {
    current_z_ = z_position;
    char buf[32];
    snprintf(buf, sizeof(buf), "%.3f", z_position);
    set_readout(z_text_subject_, buf);
    if (state_ == State::ADJUSTING) {
        refresh_guide();
    }

    if (subjects_initialized_) {
        lv_subject_set_int(&z_microns_subject_, static_cast<int>(z_position * 1000.0f));
    }
}

void ZOffsetCalibrationPanel::on_calibration_result(bool success, const std::string& message) {
    if (!success) {
        lv_subject_set_int(&accepting_subject_, 0);
    }
    if (success) {
        // Update final offset display
        const std::string accepted =
            fmt::format(lv_tr("Accepted Z Position: {:.3f}"), final_offset_);
        set_readout(final_text_subject_, accepted.c_str());
        set_state(State::COMPLETE);
    } else {
        set_readout(error_text_subject_, message.c_str());
        set_state(State::ERROR);
        // A failed run can leave Klipper in manual probe mode, which keeps a
        // dialog open in Mainsail and Fluidd.
        abort_session_if_open();
    }
}

// GLOBAL INSTANCE AND ROW CLICK HANDLER

void init_zoffset_row_handler() {
    register_xml_callbacks({
        {"on_zoffset_row_clicked",
         [](lv_event_t*) {
             spdlog::debug("[ZOffsetCal] Z-Offset row clicked");
             auto& overlay = get_global_zoffset_cal_panel();
             overlay.set_api(get_moonraker_api());
             overlay.show(lv_screen_active());
         }},
    });
    spdlog::trace("[ZOffsetCal] Row click callback registered");
}

void init_zoffset_event_callbacks() {
    // NOTE: Event callbacks are now registered by init_subjects() in the global instance.
    // This function is kept for backward compatibility but is effectively a no-op
    // if init_subjects() has already been called.
    auto& overlay = get_global_zoffset_cal_panel();
    if (!overlay.are_subjects_initialized()) {
        overlay.init_subjects();
    }
    spdlog::debug("[ZOffsetCal] Event callbacks registration verified");
}

ZOffsetCalibrationPanel& get_global_zoffset_cal_panel() {
    return helix::lazy_global<ZOffsetCalibrationPanel>("ZOffsetCalibrationPanel");
}
