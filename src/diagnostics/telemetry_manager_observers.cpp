// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "active_material_provider.h"
#include "ams_backend_row.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "i_moonraker_api.h"
#include "klippy_state.h"
#include "moonraker_types.h"
#include "print_stop_reason.h"
#include "printer_discovery.h"
#include "printer_event_journal.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "system/telemetry_manager.h"
#include "system/telemetry_outcomes.h"
#include "temperature_rules.h"
#include "tool_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <utility>

using namespace helix;

// Print Outcome Observer

namespace {

/// Tracks the previous print state to detect transitions to terminal states
// RAW_PRINT_STATE_OK: telemetry classifies the printer's own transitions.
// FIRST-TICK: seeded to STANDBY, so connecting to an already-running printer
// reads as one STANDBY -> PRINTING edge and resets the phase tracker. Harmless -
// nothing has been collected at that point - but do not copy the pattern into a
// site where a false first edge would discard data.
PrintJobState s_telemetry_prev_state = PrintJobState::STANDBY;

/// Guards against false completion on startup (first update may be stale)
bool s_telemetry_first_update = false;

/// Tracks the highest print start phase reached during the current print.
/// PrintStartPhase resets to IDLE after startup completes, so we capture the
/// max value seen to report how many phases were completed.
int s_telemetry_max_phase = 0;

/// Cached filament metadata from file metadata fetch at print start.
/// Written via queue_update (main thread), read on main thread at print end.
std::string s_telemetry_filament_type;
float s_telemetry_filament_used_mm = 0.0f;

/// Highest nozzle and bed targets (decidegrees) set while the job ran. End and
/// cancel gcode turn the heaters off before the printer reports the job over,
/// so the targets read at that moment are usually zero.
int s_telemetry_peak_nozzle_deci = 0;
int s_telemetry_peak_bed_deci = 0;

void sample_target_peaks() {
    auto& temps = get_printer_state().temperature_state();
    s_telemetry_peak_nozzle_deci =
        std::max(s_telemetry_peak_nozzle_deci,
                 lv_subject_get_int(temps.get_active_extruder_target_subject()));
    s_telemetry_peak_bed_deci =
        std::max(s_telemetry_peak_bed_deci, lv_subject_get_int(temps.get_bed_target_subject()));
}

void reset_target_peaks() {
    s_telemetry_peak_nozzle_deci = 0;
    s_telemetry_peak_bed_deci = 0;
}

void on_target_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    if (s_telemetry_first_update && printer_has_job(s_telemetry_prev_state)) {
        sample_target_peaks();
    }
}

/// Highest print progress (0-100) the job reached. A cancel macro can reset
/// the file position before the printer reports the job over.
int s_telemetry_peak_progress = 0;

/// Highest layer the job reported; 0 when the slicer sent no layer info.
int s_telemetry_peak_layer = 0;

/// The loaded filament's material, as the filament database names it, seen
/// while the job ran: the fallback for a file whose metadata names none. End
/// gcode often unloads before the job is reported over.
std::string s_telemetry_lane_material;

/// The active lane's material, else the active spool's, by the name of the
/// shipped filament database row it matches. A material only the user defined
/// (free text they typed), or one no row knows, reads as empty and is never sent.
std::string active_material_type() {
    const auto active = helix::get_active_material();
    if (!active) {
        return {};
    }
    const auto shipped = filament::find_shipped_material(active->material_name);
    return shipped ? shipped->name : std::string();
}

/// cancels_sent() when the job started: a cancel the screen sent while the
/// job ran moves it.
uint32_t s_telemetry_cancels_at_start = 0;

/// Every cancel the screen has sent: through the job API, and as a macro.
uint32_t cancels_sent() {
    auto* api = get_moonraker_api();
    return (api ? api->job().cancels_sent() : 0) +
           TelemetryManager::instance().print_cancels_requested();
}

void sample_lane_material() {
    if (s_telemetry_lane_material.empty()) {
        s_telemetry_lane_material = active_material_type();
    }
}

void on_layer_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* subject) {
    if (s_telemetry_first_update && printer_has_job(s_telemetry_prev_state)) {
        s_telemetry_peak_layer = std::max(s_telemetry_peak_layer, lv_subject_get_int(subject));
    }
}

void on_progress_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* subject) {
    if (s_telemetry_first_update && printer_has_job(s_telemetry_prev_state)) {
        s_telemetry_peak_progress =
            std::max(s_telemetry_peak_progress, lv_subject_get_int(subject));
        sample_lane_material();
    }
}

/// Why the job that just ended as @p outcome stopped, as a failure class name.
std::string print_failure_class(PrintJobState outcome) {
    auto& ps = get_printer_state();
    auto& network = ps.network_state();
    const bool klippy_down = lv_subject_get_int(network.get_klippy_state_subject()) !=
                             static_cast<int>(KlippyState::READY);
    const char* message = lv_subject_get_string(ps.print_state().get_print_message_subject());
    std::string text = message ? message : "";
    if (text.empty() && klippy_down) {
        text = network.get_klippy_state_message();
    }
    if (text.empty()) {
        text = helix::recent_gcode_error(ps.print_state(), helix::wall_now_s());
    }
    auto& ams = AmsState::instance();
    const bool ams_fault =
        ams.are_subjects_initialized() &&
        (lv_subject_get_int(ams.get_ams_action_subject()) == static_cast<int>(AmsAction::ERROR) ||
         !ams.fault_cause().empty());
    helix::telemetry::FailureEvidence evidence;
    evidence.text = text;
    evidence.filament_system_fault = ams_fault;
    evidence.klippy_down = klippy_down;
    evidence.failed = outcome == PrintJobState::ERROR;
    auto* api = get_moonraker_api();
    return helix::telemetry::failure_class_name(
        helix::telemetry::classify_failure(evidence, api ? &api->hardware() : nullptr));
}

void on_print_state_changed_for_telemetry(lv_observer_t* observer, lv_subject_t* subject) {
    (void)observer;
    // PRINT_STATE_CAST_OK: `subject` IS print_state_enum. Telemetry's terminal
    // classification is deliberately on the wire.
    auto current = static_cast<PrintJobState>(lv_subject_get_int(subject));

    // Publish to off-main memory_warning context (relaxed: telemetry only).
    // Stored as the raw PrintJobState int — small integer enum, value space
    // matches what the receiver decodes.
    helix::telemetry_context::print_state_int.store(static_cast<int>(current),
                                                    std::memory_order_relaxed);

    // Skip the first callback -- state may be stale before Moonraker updates arrive
    if (!s_telemetry_first_update) {
        s_telemetry_first_update = true;
        s_telemetry_prev_state = current;
        spdlog::debug("[Telemetry] Print observer armed (initial state={})",
                      static_cast<int>(current));
        return;
    }

    // Track the highest print start phase reached during this print.
    // Read it on every state change so we capture the max before it resets to IDLE.
    auto& ps = get_printer_state();
    int phase = lv_subject_get_int(ps.print_state().get_print_start_phase_subject());
    if (phase > s_telemetry_max_phase) {
        s_telemetry_max_phase = phase;
    }

    // RAW_PRINT_STATE_OK: load-bearing. On the wire this is one reset at the
    // real start (STANDBY -> PRINTING). On the lifecycle it becomes
    // Idle -> Preparing -> Printing, so the reset would fire at
    // Preparing -> Printing and WIPE the pre-print phase data this tracker
    // exists to collect.
    // When a new print starts (transition to PRINTING from non-PAUSED), reset tracking
    if (current == PrintJobState::PRINTING && s_telemetry_prev_state != PrintJobState::PAUSED) {
        s_telemetry_max_phase = 0;
        // Re-read phase in case it's already set
        phase = lv_subject_get_int(ps.print_state().get_print_start_phase_subject());
        if (phase > s_telemetry_max_phase) {
            s_telemetry_max_phase = phase;
        }

        reset_target_peaks();
        sample_target_peaks();
        // The previous job's progress is still published until this frame's
        // virtual_sdcard update, so the new job starts from zero.
        s_telemetry_peak_progress = 0;
        s_telemetry_peak_layer = 0;
        s_telemetry_cancels_at_start = cancels_sent();

        // Reset filament cache (prevent stale data from previous print)
        s_telemetry_filament_type.clear();
        s_telemetry_filament_used_mm = 0.0f;
        s_telemetry_lane_material.clear();
        sample_lane_material();

        // Fetch file metadata to populate filament info for this print.
        // Note: if print ends before the async callback arrives, filament data
        // will be empty — this is acceptable (benign race, telemetry best-effort).
        // A job with no file behind it (a calibration tower) has no metadata.
        // The frame that starts a job publishes its state before its file name.
        helix::ui::queue_update("telemetry_manager::fetch_print_metadata", []() {
            const char* filename = lv_subject_get_string(
                get_printer_state().print_state().get_print_filename_subject());
            if (filename && helix::gcode::names_a_print_file(filename)) {
                std::string fname(filename);
                spdlog::debug("[Telemetry] Fetching metadata for filament info: {}", fname);

                auto* api = get_moonraker_api();
                if (api) {
                    api->files().get_file_metadata(
                        fname,
                        [](const FileMetadata& metadata) {
                            // Callback runs on background WebSocket thread —
                            // marshal cache write to main thread via queue_update
                            std::string ftype = metadata.filament_type;
                            float ftotal = static_cast<float>(metadata.filament_total);
                            bool has_thumb = !metadata.thumbnails.empty();
                            int64_t fsize = metadata.size;
                            int est_dur = static_cast<int>(metadata.estimated_time);
                            std::string slicer_name = metadata.slicer;
                            helix::ui::queue_update(
                                "telemetry_manager::on_print_state_changed_for_telemetry",
                                [ftype = std::move(ftype), ftotal, has_thumb, fsize, est_dur,
                                 slicer_name = std::move(slicer_name)]() {
                                    s_telemetry_filament_type = ftype;
                                    s_telemetry_filament_used_mm = ftotal;
                                    spdlog::debug(
                                        "[Telemetry] Cached filament: type='{}', total={:.1f}mm",
                                        s_telemetry_filament_type, s_telemetry_filament_used_mm);

                                    // Determine print source: "in_app" if we started it,
                                    // "external" otherwise (Mainsail, Fluidd, Obico, etc.)
                                    bool in_app =
                                        TelemetryManager::instance().consume_print_started_in_app();
                                    std::string source = in_app ? "in_app" : "external";
                                    int tools = ToolState::instance().tool_count();
                                    bool ams = lv_subject_get_int(
                                                   AmsState::instance().get_ams_type_subject()) !=
                                               static_cast<int>(AmsType::NONE);

                                    TelemetryManager::instance().record_print_start_context(
                                        source, has_thumb, fsize, est_dur, slicer_name, tools, ams);
                                });
                        },
                        [](const MoonrakerError& error) {
                            spdlog::warn(
                                "[Telemetry] Failed to fetch file metadata for filament info: {}",
                                error.message);
                        },
                        true // silent: no RPC_ERROR event for a file with no metadata
                    );
                }
            }
        });
    }

    // Terminal-outcome classification is about what the PRINTER reported, so the
    // wire question is the right one: a preparing job that never confirms is
    // retired by PrinterPrintState and must not emit an outcome event here.
    bool was_active = printer_has_job(s_telemetry_prev_state);
    bool is_terminal = job_has_ended(current);

    if (was_active && is_terminal) {
        std::string outcome;
        switch (current) {
        case PrintJobState::COMPLETE:
            outcome = "success";
            break;
        case PrintJobState::CANCELLED:
            outcome = "cancelled";
            break;
        case PrintJobState::ERROR:
            outcome = "failure";
            break;
        default:
            outcome = "unknown";
            break;
        }

        int duration_sec = lv_subject_get_int(ps.print_state().get_print_elapsed_subject());
        int phases_completed = s_telemetry_max_phase;

        // The highest targets the job set, in decidegrees.
        sample_target_peaks();
        int nozzle_temp = helix::temperature_rules::deci_to_degrees(s_telemetry_peak_nozzle_deci);
        int bed_temp = helix::temperature_rules::deci_to_degrees(s_telemetry_peak_bed_deci);

        // Use filament data cached at print start from file metadata; a file
        // that names no material falls back to the loaded lane's or spool's.
        float filament_used_mm = s_telemetry_filament_used_mm;
        std::string filament_type = s_telemetry_filament_type;
        if (filament_type.empty()) {
            filament_type = s_telemetry_lane_material;
        }
        if (filament_type.empty()) {
            filament_type = active_material_type();
        }

        helix::PrintOutcomeDetail detail;
        detail.progress_pct =
            std::max(s_telemetry_peak_progress,
                     lv_subject_get_int(ps.print_state().get_print_progress_subject()));
        const bool canceled_in_app = cancels_sent() != s_telemetry_cancels_at_start;
        if (current == PrintJobState::CANCELLED) {
            detail.cancel_origin = canceled_in_app ? "in_app" : "external";
            const int layer =
                std::max(s_telemetry_peak_layer,
                         lv_subject_get_int(ps.print_state().get_print_layer_current_subject()));
            if (layer > 0) {
                detail.cancelled_first_layer = layer <= 1 ? 1 : 0;
            }
        }
        if (current != PrintJobState::COMPLETE) {
            detail.failure_class = print_failure_class(current);
        }

        spdlog::info("[Telemetry] Print {} - duration={}s, phases={}, nozzle={}C, bed={}C, "
                     "filament='{}' {:.0f}mm, progress={}%, cancel_origin='{}', failure='{}'",
                     outcome, duration_sec, phases_completed, nozzle_temp, bed_temp, filament_type,
                     filament_used_mm, detail.progress_pct, detail.cancel_origin,
                     detail.failure_class);

        TelemetryManager::instance().record_print_outcome(outcome, duration_sec, phases_completed,
                                                          filament_used_mm, filament_type,
                                                          nozzle_temp, bed_temp, detail);

        // Reset phase tracking for next print
        s_telemetry_max_phase = 0;
    }

    s_telemetry_prev_state = current;
}

} // anonymous namespace

namespace {

helix::telemetry::FilamentOpTracker s_filament_op_tracker;

/// The filament system's fault, as its classifier reads it: the standing
/// fault's cause, else the backend's operation line. This runs under an
/// observer of the action subject, which can fire before AmsState's own, so
/// the cause is brought up to date first.
std::string filament_fault_text() {
    auto& ams = AmsState::instance();
    ams.refresh_fault_cause();
    if (!ams.fault_cause().empty()) {
        return ams.fault_cause();
    }
    AmsBackend* backend = ams.get_backend();
    return backend ? backend->get_system_info().operation_detail : std::string();
}

void on_ams_action_changed_for_telemetry(lv_observer_t* /*observer*/, lv_subject_t* subject) {
    using namespace helix::telemetry;
    const auto action = static_cast<AmsAction>(lv_subject_get_int(subject));
    if (action == AmsAction::IDLE) {
        const AmsBackend* stopped = AmsState::instance().get_backend();
        if (stopped && stopped->get_system_info().operation_stopped) {
            s_filament_op_tracker.discard();
            return;
        }
    }
    // A load during PRINT_START (Preparing) is part of the print too.
    const bool printing =
        job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
    const auto done =
        s_filament_op_tracker.on_action(action, std::chrono::steady_clock::now(), printing);
    if (!done) {
        return;
    }
    const FilamentOpError error = done->outcome == FilamentOpOutcome::Failed
                                      ? classify_filament_op_error(filament_fault_text())
                                      : FilamentOpError::NoError;
    const auto type = AmsState::instance().primary_type();
    const char* backend = ams_type_telemetry_slug(type ? *type : AmsType::NONE);
    spdlog::info("[Telemetry] filament_op {} {} on {} - error={}, {}s, during_print={}",
                 filament_op_name(done->op), filament_op_outcome_name(done->outcome), backend,
                 filament_op_error_name(error), done->duration_sec, done->during_print);
    TelemetryManager::instance().record_filament_op(backend, done->op, done->outcome, error,
                                                    done->duration_sec, done->during_print);
}

} // namespace

std::vector<ObserverGuard> TelemetryManager::init_filament_op_observer() {
    s_filament_op_tracker = {};
    auto& ams = AmsState::instance();
    std::vector<ObserverGuard> guards;
    guards.emplace_back(ams.get_ams_action_subject(), on_ams_action_changed_for_telemetry, nullptr);
    guards.back().set_alive_token(ams.get_subjects_lifetime());
    return guards;
}

void TelemetryManager::notify_filament_op_cancel_requested() {
    s_filament_op_tracker.note_cancel_requested();
}

std::vector<ObserverGuard> TelemetryManager::init_print_outcome_observer() {
    // Reset state tracking on (re)initialization
    s_telemetry_first_update = false;
    // RAW_PRINT_STATE_OK: re-seed on disconnect; see the declaration.
    s_telemetry_prev_state = PrintJobState::STANDBY;
    s_telemetry_max_phase = 0;
    s_telemetry_filament_type.clear();
    s_telemetry_filament_used_mm = 0.0f;
    s_telemetry_peak_progress = 0;
    s_telemetry_peak_layer = 0;
    s_telemetry_lane_material.clear();
    reset_target_peaks();

    spdlog::debug("[Telemetry] Print outcome observer registered");
    auto& ps = get_printer_state();
    std::vector<ObserverGuard> guards;
    // RAW_PRINT_STATE_OK: the outcome record classifies the job by its raw end state.
    guards.emplace_back(ps.print_state().get_print_state_enum_subject(),
                        on_print_state_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.temperature_state().get_active_extruder_target_subject(),
                        on_target_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.temperature_state().get_bed_target_subject(),
                        on_target_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.print_state().get_print_progress_subject(),
                        on_progress_changed_for_telemetry, nullptr);
    guards.emplace_back(ps.print_state().get_print_layer_current_subject(),
                        on_layer_changed_for_telemetry, nullptr);
    return guards;
}
