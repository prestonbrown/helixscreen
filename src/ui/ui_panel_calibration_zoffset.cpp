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
#include "ui_z_offset_indicator.h"

#include "ams_error.h"
#include "app_globals.h"
#include "config.h"
#include "display_numbering.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "moonraker_api.h"
#include "motion_presets.h"
#include "observer_factory.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"
#include "probe_preparation.h"
#include "probe_sensor_manager.h"
#include "probe_sensor_types.h"
#include "static_panel_registry.h"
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
#include <cstdio>
#include <cstdlib>
#include <memory>

using namespace helix;
using helix::ui::observe;

// ============================================================================
// STATIC STATE
// ============================================================================

// State subject (0=IDLE, 1=PROBING, 2=ADJUSTING, 3=SAVING, 4=COMPLETE, 5=ERROR)
static lv_subject_t s_zoffset_cal_state;
// Warm bed toggle subject (0=off, 1=on)
static lv_subject_t s_zoffset_warm_bed;
static bool s_callbacks_registered = false;

/// Default bed temperature for calibration warm-up (°C)
static constexpr int kDefaultWarmBedTemp = 45;

// ============================================================================
// CONSTRUCTOR / DESTRUCTOR
// ============================================================================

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
    saved_z_offset_display_ = nullptr;
    z_position_display_ = nullptr;
    final_offset_label_ = nullptr;
    error_message_ = nullptr;
}

// ============================================================================
// SUBJECT REGISTRATION
// ============================================================================

void ZOffsetCalibrationPanel::init_subjects() {
    if (subjects_initialized_) {
        spdlog::debug("[ZOffsetCal] Subjects already initialized");
        return;
    }

    spdlog::debug("[ZOffsetCal] Initializing subjects");

    // Register state subject (shared across all instances)
    UI_MANAGED_SUBJECT_INT(s_zoffset_cal_state, 0, "zoffset_cal_state", subjects_);
    // Warm bed toggle (default off)
    UI_MANAGED_SUBJECT_INT(s_zoffset_warm_bed, 0, "zoffset_warm_bed", subjects_);

    subjects_initialized_ = true;

    // Register XML event callbacks (once globally)
    if (!s_callbacks_registered) {
        register_xml_callbacks({
            {"on_zoffset_start_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_start_clicked(); }},
            {"on_zoffset_abort_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_abort_clicked(); }},
            {"on_zoffset_accept_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_accept_clicked(); }},
            {"on_zoffset_done_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_done_clicked(); }},
            {"on_zoffset_console_clicked",
             [](lv_event_t*) { get_global_console_panel().show(lv_screen_active()); }},
            {"on_zoffset_retry_clicked",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_retry_clicked(); }},
            {"on_zoffset_z_adjust",
             [](lv_event_t* e) {
                 const char* delta_str = static_cast<const char*>(lv_event_get_user_data(e));
                 if (delta_str) {
                     float delta = strtof(delta_str, nullptr);
                     spdlog::debug("[ZOffsetCal] Z adjust: {} (from user_data \"{}\")", delta,
                                   delta_str);
                     get_global_zoffset_cal_panel().handle_z_adjust(delta);
                 }
             }},
            {"on_zoffset_warm_bed_toggled",
             [](lv_event_t*) { get_global_zoffset_cal_panel().handle_warm_bed_toggled(); }},
        });

        s_callbacks_registered = true;
    }

    spdlog::debug("[ZOffsetCal] Subjects and callbacks registered");
}

// ============================================================================
// CREATE / SETUP
// ============================================================================

lv_obj_t* ZOffsetCalibrationPanel::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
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

    // Find display elements (for programmatic updates not covered by subject bindings)
    saved_z_offset_display_ =
        helix::ui::find_required(overlay_root_, "saved_z_offset_display", get_name());
    z_position_display_ = helix::ui::find_required(overlay_root_, "z_position_display", get_name());
    final_offset_label_ = helix::ui::find_required(overlay_root_, "final_offset_label", get_name());
    error_message_ = helix::ui::find_required(overlay_root_, "error_message", get_name());

    // Set initial state
    set_state(State::IDLE);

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
                self->set_state(State::ADJUSTING);

                // Populate saved z-offset display (snapshot value before calibration)
                if (self->saved_z_offset_display_) {
                    PrinterState& state = get_printer_state();
                    int saved_microns = state.get_configured_z_offset_microns();
                    char buf[32];
                    snprintf(buf, sizeof(buf), "%.3f mm", saved_microns / 1000.0);
                    lv_label_set_text(self->saved_z_offset_display_, buf);
                    spdlog::debug("[ZOffsetCal] Saved z-offset: {} microns ({} mm)", saved_microns,
                                  saved_microns / 1000.0);
                }
            } else if (!is_active && self->state_ == State::ADJUSTING) {
                // Manual probe mode ended externally (G28 from console, printer error, ABORT from
                // macros) The state should already have been changed by button handlers for
                // user-initiated actions, but this catches cases where Klipper ends the session
                // externally
                spdlog::info("[ZOffsetCal] Manual probe ended externally, returning to IDLE");
                self->set_state(State::IDLE);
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

    spdlog::debug("[ZOffsetCal] Widget setup complete");
}

// ============================================================================
// LIFECYCLE HOOKS
// ============================================================================

void ZOffsetCalibrationPanel::on_activate() {
    // Call base class first
    OverlayBase::on_activate();

    spdlog::debug("[ZOffsetCal] on_activate()");

    // A wake from the screensaver resumes what the panel showed: a warm-up, a
    // probe, a save or a result that landed behind it, and the reference-tool
    // question if it was open.
    const bool waking = take_wake();
    if (waking && state_ != State::IDLE) {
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
        update_z_position(current_z_);
        return;
    }

    // Normal activation: reset to idle state
    set_state(State::IDLE);

    // Reset Z position display and tracking
    current_z_ = 0.0f;
    final_offset_ = 0.0f;
    cumulative_z_delta_ = 0.0f;
    if (z_position_display_) {
        lv_label_set_text(z_position_display_, "Z: 0.000");
    }

    // Reset the visual indicator
    if (overlay_root_) {
        lv_obj_t* indicator =
            helix::ui::find_required(overlay_root_, "z_offset_indicator", get_name());
        if (indicator) {
            ui_z_offset_indicator_set_value(indicator, 0);
        }
    }

    // The paper test intro would promise a calibration this panel cannot run.
    show_console_only_notice();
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
        if (reason == DeactivateReason::NavigateAway) {
            spdlog::info("[ZOffsetCal] Aborting calibration on deactivate");
            send_abort(); // send_abort() calls turn_off_bed_if_needed()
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

    // Cancel any pending operation timeout
    operation_guard_.end();

    // Unregister from NavigationManager while overlay_root_ is still valid
    if (overlay_root_) {
        helix::nav::unregister_overlay(overlay_root_);
    }

    // Nullify widget pointers BEFORE resetting observers — any cascading
    // observer callbacks during teardown will see null and bail out.
    saved_z_offset_display_ = nullptr;
    z_position_display_ = nullptr;
    final_offset_label_ = nullptr;
    error_message_ = nullptr;

    // Reset ObserverGuards (applying [L020])
    manual_probe_active_observer_.reset();
    manual_probe_z_observer_.reset();
    klippy_state_observer_.reset();
    bed_temp_lifetime_.reset();
    bed_temp_observer_.reset();

    // Call base class to set cleanup_called_ flag
    OverlayBase::cleanup();
}

void ZOffsetCalibrationPanel::on_ui_destroyed() {
    // The tree is gone: no observer or late result may reach its labels. The
    // run itself lives in state_ and the state subject.
    saved_z_offset_display_ = nullptr;
    z_position_display_ = nullptr;
    final_offset_label_ = nullptr;
    error_message_ = nullptr;
    manual_probe_active_observer_.reset();
    manual_probe_z_observer_.reset();
}

// ============================================================================
// STATE MANAGEMENT
// ============================================================================

void ZOffsetCalibrationPanel::set_state(State new_state) {
    spdlog::debug("[ZOffsetCal] State change: {} -> {}", static_cast<int>(state_),
                  static_cast<int>(new_state));
    state_ = new_state;
    if (new_state == State::IDLE || new_state == State::COMPLETE || new_state == State::ERROR ||
        new_state == State::CONSOLE_ONLY) {
        latched_strategy_.reset();
    }

    // Manage operation timeout guard based on state transitions
    switch (new_state) {
    case State::WARMING:
        operation_guard_.begin(kWarmingTimeoutMs, [this] {
            turn_off_bed_if_needed();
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
    case State::CONSOLE_ONLY:
        operation_guard_.end();
        end_saving_restart_watch();
        save_restart_latch_.reset(); // Leaving SAVING — a later save starts clean
        bed_temp_lifetime_.reset();
        bed_temp_observer_.reset(); // Stop watching bed temp when not warming
        break;
    }

    // Update subject - XML bindings handle visibility automatically
    lv_subject_set_int(&s_zoffset_cal_state, static_cast<int>(new_state));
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
    operation_guard_.begin(kSavingTimeoutMs, [this] {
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

// ============================================================================
// GCODE COMMANDS (strategy-aware dispatch)
// ============================================================================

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
static std::string per_head_refusal() {
    return lv_tr("Each head keeps its own Z offset on this printer. Use its tool offset "
                 "calibration instead.");
}

bool ZOffsetCalibrationPanel::show_console_only_notice() {
    if (!zoffset_cal::console_calibration_only(run_strategy(), run_probe_type())) {
        return false;
    }
    set_state(State::CONSOLE_ONLY);
    turn_off_bed_if_needed();
    return true;
}

void ZOffsetCalibrationPanel::start_calibration() {
    if (show_console_only_notice()) {
        return;
    }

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
        spdlog::warn("[ZOffsetCal] Refusing to start: each head's own Z offset is applied at "
                     "pickup");
        on_calibration_result(false, per_head_refusal());
        return;
    }

    if (tool_confirm_pending_) {
        return; // the mounted-tool question is already on screen
    }

    // A tool changer's probe offset can belong to one tool. Asking rather than
    // mounting it keeps a calibration entry from starting a tool change.
    PrinterState& ps = get_printer_state();
    // Compared as heads: the reference is a printer tool, and where tools are
    // lanes the mounted lane stands for the head it sits in.
    const auto reference = tool_offsets::probe_reference_tool(ps.get_discovery());
    const auto& tools = ToolState::instance();
    if (zoffset_cal::mounted_reference_gate(run_strategy(), reference, tools) ==
        zoffset_cal::ToolGate::ConfirmFirst) {
        confirm_tool_then_start(*reference, tools.active_tool_index());
        return;
    }
    begin_calibration();
}

void ZOffsetCalibrationPanel::confirm_tool_then_start(int reference_tool, int active_tool) {
    const auto& tools = ToolState::instance();
    const std::string reference =
        helix::ui::active_head_name_label(tools.head_identity_for_offset_tool(reference_tool));
    const std::string message =
        active_tool >= 0
            ? fmt::format(fmt::runtime(lv_tr("{0} is mounted. With one shared probe, calibrate "
                                             "with {1}. Continue with {0}?")),
                          helix::ui::active_head_name_label_for_tool(active_tool), reference)
            : fmt::format(fmt::runtime(lv_tr("No tool is known to be mounted. With one shared "
                                             "probe, calibrate with {}. Continue anyway?")),
                          reference);
    spdlog::info("[ZOffsetCal] Tool {} mounted, probe reference is {}: asking first", active_tool,
                 reference);

    tool_confirm_pending_ = true;
    helix::ui::ConfirmOptions opts;
    auto declined = [this]() {
        tool_confirm_pending_ = false;
        tool_confirm_dialog_ = nullptr;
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
    // Check if warm bed is requested
    bool warm_bed = lv_subject_get_int(&s_zoffset_warm_bed) == 1;
    if (warm_bed) {
        auto* cfg = Config::get_instance();
        int temp = cfg->get<int>("/calibration/warm_bed_temp", kDefaultWarmBedTemp);
        warm_bed_target_deci_ =
            helix::ui::temperature::degrees_to_deci(temp); // Convert °C to decidegrees

        // Send non-blocking M140 to start heating
        char cmd[32];
        snprintf(cmd, sizeof(cmd), "M140 S%d", temp);
        spdlog::info("[ZOffsetCal] Warming bed to {}°C for calibration", temp);
        bed_was_warmed_ = true;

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

                spdlog::trace("[ZOffsetCal] Bed temp: {}.{}°C (target: {}°C)", temp_deci / 10,
                              temp_deci % 10,
                              helix::ui::temperature::deci_to_degrees(self->warm_bed_target_deci_));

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

        const auto approach = zoffset_cal::calibration_approach(
            approach_inputs(*api_, ps, ReadingPoint::Nozzle, all_homed));
        if (!approach.nozzle) {
            // Lowering to Z0.1 at a guessed XY can put the nozzle off the plate.
            spdlog::warn(
                "[ZOffsetCal] Plate bounds unknown, not starting gcode_offset calibration");
            on_calibration_result(false, lv_tr("Bed size unknown"));
            return;
        }
        std::string gcode = approach.gcode + "G1 Z0.1 F300";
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

        const auto probe = helix::sensors::ProbeSensorManager::instance().active_probe();
        const auto command = zoffset_cal::calibration_command(
            strategy, run_probe_type(), probe ? std::string_view(probe->sensor_name) : "");
        const std::string& calibrate_cmd = command.gcode;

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
        spdlog::warn("[ZOffsetCal] Refusing to accept: each head's own Z offset is applied at "
                     "pickup");
        on_calibration_result(false, per_head_refusal());
        return;
    }

    const auto strategy = run_strategy();
    final_offset_ = current_z_;
    on_calibration_result(true, "");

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
        std::string cmd = fmt::format("SET_GCODE_OFFSET Z={:.3f}", cumulative_z_delta_);
        if (lv_subject_get_int(get_printer_state().print_state().get_print_active_subject()) == 0) {
            std::string clear =
                helix::zoffset::stale_probe_delta_clear_gcode(get_printer_state().get_discovery());
            if (!clear.empty()) {
                cmd = clear + "\n" + cmd;
            }
            // Firmware that stores the offset only when a print ends needs its
            // own save, or the next print start replaces this value. Only where
            // a stored value has been reported: macros that merely share the
            // names may have no store behind them.
            const std::string store =
                helix::zoffset::idle_store_gcode(get_printer_state().get_discovery());
            if (!store.empty() &&
                get_printer_state().get_persisted_z_offset_microns().has_value()) {
                cmd += "\n" + store;
            }
        }
        spdlog::info("[ZOffsetCal] Applying gcode_offset: {}", cmd);

        auto tok = lifetime_.token();
        api_->execute_gcode(
            cmd,
            [this, tok]() {
                // No bg-thread tok.expired() — tok.defer() gates on the main thread (L081).
                spdlog::info("[ZOffsetCal] SET_GCODE_OFFSET applied — firmware/macros handle save");
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(gcode_offset_ok)",
                          [this]() { on_calibration_result(true, ""); });
            },
            [this, tok](const MoonrakerError& err) {
                // No bg-thread tok.expired() — tok.defer() gates on the main thread (L081).
                spdlog::error("[ZOffsetCal] SET_GCODE_OFFSET failed: {}", err.message);
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(gcode_fail)", [this]() {
                    on_calibration_result(false, lv_tr("Failed to set Z-offset"));
                });
            });
    } else if (!helix::zoffset::save_enabled()) {
        // Saving is off for this printer: ACCEPT stages the result for Klipper's
        // next SAVE_CONFIG and nothing here sends one. The complete state says so.
        spdlog::info("[ZOffsetCal] Z-offset saving is off - sending ACCEPT without saving");
        auto tok = lifetime_.token();
        api_->execute_gcode(
            "ACCEPT",
            [this, tok]() {
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(accept_nosave_ok)",
                          [this]() { on_calibration_result(true, ""); });
            },
            [this, tok](const MoonrakerError& err) {
                tok.defer("ZOffsetCalibrationPanel::on_calibration_result(accept_nosave_fail)",
                          [this, err]() {
                              on_calibration_result(
                                  false, fmt::format(fmt::runtime(lv_tr("ACCEPT failed: {}")),
                                                     err.localized_message()));
                          });
            });
    } else {
        // Probe/endstop: ACCEPT then apply+save
        spdlog::info("[ZOffsetCal] Sending ACCEPT");
        set_state(State::SAVING);

        // Token + api captured on the main thread so the bg-thread ACCEPT callback never
        // touches `this` members (no bg-thread lifetime_.token()/api_ access). api_ (the
        // IMoonrakerAPI) outlives the panel; all `this` work is deferred to the main thread (L081).
        auto accept_token = lifetime_.token();
        api_->execute_gcode(
            "ACCEPT",
            [this, strategy, api = api_, accept_token]() {
                spdlog::info("[ZOffsetCal] ACCEPT success, applying and saving");
                helix::zoffset::save_accepted_calibration(
                    api, save_config_watch_, strategy,
                    [this, accept_token]() {
                        accept_token.defer(
                            "ZOffsetCalibrationPanel::on_calibration_result(accept_ok)",
                            [this]() { on_calibration_result(true, ""); });
                    },
                    [this, accept_token](const std::string& error) {
                        std::string msg = error;
                        accept_token.defer(
                            "ZOffsetCalibrationPanel::on_calibration_result(accept_save_fail)",
                            [this, msg = std::move(msg)]() { on_calibration_result(false, msg); });
                    },
                    &get_printer_state());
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
            // A scan-probe ACCEPT replies only after its post-test sweep (an
            // eddy coil sweep), which can outlast the default timeout.
            IAdvancedAPI::kProbingTimeoutMs);
    }
}

void ZOffsetCalibrationPanel::send_abort() {
    if (!api_)
        return;

    // If warming, just cancel heating — no calibration gcode was sent yet
    if (state_ == State::WARMING) {
        spdlog::info("[ZOffsetCal] Aborting during bed warming");
        turn_off_bed_if_needed();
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
        send_manual_probe_abort();
    }

    turn_off_bed_if_needed();
    set_state(State::IDLE);
}

void ZOffsetCalibrationPanel::send_manual_probe_abort() {
    spdlog::info("[ZOffsetCal] Sending ABORT");
    api_->execute_gcode(
        "ABORT", []() { spdlog::info("[ZOffsetCal] Aborted"); },
        [](const MoonrakerError& err) {
            spdlog::warn("[ZOffsetCal] ABORT failed: {}", err.message);
        },
        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

void ZOffsetCalibrationPanel::abort_manual_probe_if_active() {
    if (!api_ ||
        lv_subject_get_int(
            get_printer_state().calibration_state().get_manual_probe_active_subject()) == 0) {
        return;
    }
    send_manual_probe_abort();
}

// ============================================================================
// EVENT HANDLERS
// ============================================================================

void ZOffsetCalibrationPanel::handle_start_clicked() {
    spdlog::debug("[ZOffsetCal] Start clicked");
    start_calibration(); // Enters WARMING or PROBING depending on warm bed toggle
}

void ZOffsetCalibrationPanel::handle_z_adjust(float delta) {
    if (state_ != State::ADJUSTING)
        return;
    adjust_z(delta);

    // Flash the direction indicator
    if (overlay_root_) {
        lv_obj_t* indicator =
            helix::ui::find_required(overlay_root_, "z_offset_indicator", get_name());
        if (indicator) {
            ui_z_offset_indicator_flash_direction(indicator, delta > 0 ? 1 : -1);
        }
    }
}

void ZOffsetCalibrationPanel::handle_accept_clicked() {
    spdlog::debug("[ZOffsetCal] Accept clicked");
    send_accept();
}

void ZOffsetCalibrationPanel::handle_abort_clicked() {
    spdlog::debug("[ZOffsetCal] Abort clicked");
    send_abort();
}

void ZOffsetCalibrationPanel::handle_done_clicked() {
    spdlog::debug("[ZOffsetCal] Done clicked");
    set_state(State::IDLE);
    helix::nav::go_back();
}

void ZOffsetCalibrationPanel::handle_retry_clicked() {
    spdlog::debug("[ZOffsetCal] Retry clicked");
    abort_manual_probe_if_active();
    set_state(State::IDLE);
}

void ZOffsetCalibrationPanel::handle_warm_bed_toggled() {
    int current = lv_subject_get_int(&s_zoffset_warm_bed);
    int toggled = current ? 0 : 1;
    lv_subject_set_int(&s_zoffset_warm_bed, toggled);
    spdlog::info("[ZOffsetCal] Warm bed toggled: {}", toggled ? "on" : "off");
}

void ZOffsetCalibrationPanel::turn_off_bed_if_needed() {
    if (!bed_was_warmed_ || !api_)
        return;

    bed_was_warmed_ = false;
    spdlog::info("[ZOffsetCal] Turning off bed heater after calibration");
    api_->execute_gcode(
        "M140 S0", []() { spdlog::debug("[ZOffsetCal] Bed heater off"); },
        // Log-only handler — see adjust_z().
        [](const MoonrakerError& err) {
            spdlog::warn("[ZOffsetCal] Failed to turn off bed: {}", err.message);
        },
        /*timeout_ms=*/0, /*silent=*/false, /*on_queued=*/nullptr,
        /*caller_surfaces_errors=*/false);
}

// ============================================================================
// PUBLIC METHODS
// ============================================================================

void ZOffsetCalibrationPanel::update_z_position(float z_position) {
    current_z_ = z_position;
    if (z_position_display_) {
        char buf[32];
        snprintf(buf, sizeof(buf), "Z: %.3f", z_position);
        lv_label_set_text(z_position_display_, buf);
    }

    // Update the visual indicator (convert mm to microns)
    if (overlay_root_) {
        lv_obj_t* indicator =
            helix::ui::find_required(overlay_root_, "z_offset_indicator", get_name());
        if (indicator) {
            int microns = static_cast<int>(z_position * 1000.0f);
            ui_z_offset_indicator_set_value(indicator, microns);
        }
    }
}

void ZOffsetCalibrationPanel::on_calibration_result(bool success, const std::string& message) {
    if (success) {
        // Update final offset display
        if (final_offset_label_) {
            const std::string accepted =
                fmt::format(lv_tr("Accepted Z Position: {:.3f}"), final_offset_);
            lv_label_set_text(final_offset_label_, accepted.c_str());
        }
        turn_off_bed_if_needed();
        set_state(State::COMPLETE);
    } else {
        if (error_message_) {
            lv_label_set_text(error_message_, message.c_str());
        }
        set_state(State::ERROR);
        // An open session keeps the manual probe dialog up in Mainsail and Fluidd.
        abort_manual_probe_if_active();
    }
}

// ============================================================================
// GLOBAL INSTANCE AND ROW CLICK HANDLER
// ============================================================================

void init_zoffset_row_handler() {
    register_xml_callbacks({
        {"on_zoffset_row_clicked",
         [](lv_event_t*) {
             spdlog::debug("[ZOffsetCal] Z-Offset row clicked");
             auto& overlay = get_global_zoffset_cal_panel();
             overlay.set_api(get_moonraker_api());
             overlay.show(lv_display_get_screen_active(nullptr));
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
