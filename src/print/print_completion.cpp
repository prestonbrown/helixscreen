// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_completion.h"

#include "ui_confetti.h"
#include "ui_error_reporting.h"
#include "ui_filename_utils.h"
#include "ui_format_utils.h"
#include "ui_heater_config.h"
#include "ui_icon.h"
#include "ui_modal.h"
#include "ui_nav.h"
#include "ui_panel_print_status.h"
#include "ui_toast_manager.h"

#include "app_globals.h"
#include "audio_settings_manager.h"
#include "display_manager.h"
#include "display_settings_manager.h"
#include "fault_modal_registry.h"
#include "format_utils.h"
#include "moonraker_api.h"
#include "moonraker_manager.h"
#include "plr_plugin_rpc.h"
#include "printer_state.h"
#include "sound_manager.h"
#include "static_subject_registry.h"
#include "subject_managed_panel.h"
#include "temperature_controller.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <lvgl.h>

using helix::gcode::get_job_display_name;
using helix::gcode::resolve_gcode_filename;

namespace helix {

// --- Subjects for declarative XML bindings in print_completion_modal.xml ---
static bool s_subjects_initialized = false;
static SubjectManager s_subjects;

// String subjects with backing buffers
static char s_title_buf[64];
static lv_subject_t s_title_subject;

static char s_filename_buf[256];
static lv_subject_t s_filename_subject;

static char s_duration_buf[64];
static lv_subject_t s_duration_subject;

static char s_estimate_buf[64];
static lv_subject_t s_estimate_subject;

static char s_layers_buf[64];
static lv_subject_t s_layers_subject;

static char s_filament_buf[64];
static lv_subject_t s_filament_subject;

// Int subjects for visibility flags (1=visible, 0=hidden)
static lv_subject_t s_has_estimate_subject;
static lv_subject_t s_has_filament_subject;

static void init_completion_subjects() {
    if (s_subjects_initialized)
        return;

    lv_subject_init_string(&s_title_subject, s_title_buf, nullptr, sizeof(s_title_buf), "");
    lv_subject_init_string(&s_filename_subject, s_filename_buf, nullptr, sizeof(s_filename_buf),
                           "");
    lv_subject_init_string(&s_duration_subject, s_duration_buf, nullptr, sizeof(s_duration_buf),
                           "");
    lv_subject_init_string(&s_estimate_subject, s_estimate_buf, nullptr, sizeof(s_estimate_buf),
                           "");
    lv_subject_init_string(&s_layers_subject, s_layers_buf, nullptr, sizeof(s_layers_buf), "");
    lv_subject_init_string(&s_filament_subject, s_filament_buf, nullptr, sizeof(s_filament_buf),
                           "");
    lv_subject_init_int(&s_has_estimate_subject, 1);
    lv_subject_init_int(&s_has_filament_subject, 1);

    s_subjects.publish("print_completion_title", &s_title_subject);
    s_subjects.publish("print_completion_filename", &s_filename_subject);
    s_subjects.publish("print_completion_duration", &s_duration_subject);
    s_subjects.publish("print_completion_estimate", &s_estimate_subject);
    s_subjects.publish("print_completion_layers", &s_layers_subject);
    s_subjects.publish("print_completion_filament", &s_filament_subject);
    s_subjects.publish("print_completion_has_estimate", &s_has_estimate_subject);
    s_subjects.publish("print_completion_has_filament", &s_has_filament_subject);

    s_subjects_initialized = true;

    StaticSubjectRegistry::instance().register_deinit("PrintCompletion", []() {
        if (!s_subjects_initialized)
            return;
        s_subjects.deinit_all();
        s_subjects_initialized = false;
    });
}

// Helper to cleanup the staged G-code copy after a print ends
static void cleanup_helix_temp_file(const std::string& filename) {
    if (!helix::gcode::is_uploaded_rewrite_path(filename)) {
        return; // Not a copy we staged
    }

    auto* mgr = get_moonraker_manager();
    if (!mgr) {
        spdlog::warn("[PrintComplete] Cannot cleanup temp file - MoonrakerManager not available");
        return;
    }

    auto* api = mgr->api();
    if (!api) {
        spdlog::warn("[PrintComplete] Cannot cleanup temp file - API not available");
        return;
    }

    // Moonraker's delete_file requires full path including root
    std::string full_path = "gcodes/" + filename;
    spdlog::info("[PrintComplete] Cleaning up temp file: {}", full_path);

    api->files().delete_file(
        full_path,
        [filename]() { spdlog::info("[PrintComplete] Deleted temp file: {}", filename); },
        [filename](const MoonrakerError& err) {
            // Log but don't show error to user - cleanup is best-effort
            spdlog::warn("[PrintComplete] Failed to delete temp file {}: {}", filename,
                         err.message);
        });
}

bool started_new_job(PrintState lifecycle) {
    return lifecycle == PrintState::Preparing || lifecycle == PrintState::Printing;
}

bool began_new_job(PrintState prev, PrintState current) {
    return started_new_job(current) && !started_new_job(prev) && prev != PrintState::Paused;
}

// Helper to show the rich print completion modal
bool should_notify_print_ended(PrintState prev, PrintState current, PrintOutcome outcome) {
    const bool is_terminal = (current == PrintState::Complete || current == PrintState::Cancelled ||
                              current == PrintState::Error);
    if (!is_terminal) {
        return false;
    }
    if (prev == PrintState::Printing || prev == PrintState::Paused) {
        return true;
    }

    // A print that dies INSIDE PRINT_START never passes through Printing: a live
    // pre-print phase outranks the job state, so the lifecycle holds at Preparing
    // while print_stats already reads printing, and when the phase clears it goes
    // straight Preparing -> terminal. Nothing reported those - not here, and not
    // the preparing-exit observer either, because the preparing job was retired
    // as Confirmed the moment the printer took it.
    //
    // The outcome is what makes this safe to accept. It is recorded on the
    // job-state transition into a terminal value and cleared by
    // begin_preparing(), so during a HOST-side block - where print_stats still
    // holds the previous job's terminal state and clearing the phase would also
    // derive Preparing -> Complete - it reads NONE. Without that term this arm
    // would announce "Print Complete!" for a print that ended minutes ago, which
    // is the stale-badge report this whole branch started from.
    return prev == PrintState::Preparing && outcome != PrintOutcome::NONE;
}

CompletionAlertDecision decide_completion_alert(bool ended_in_error, CompletionAlertMode mode,
                                                bool on_print_status) {
    CompletionAlertDecision d;
    if (ended_in_error) {
        d.wake = true;
        d.modal = true;
        return d;
    }
    if (mode == CompletionAlertMode::OFF) {
        return d;
    }
    // The print status panel shows the result itself, but only on a lit display.
    d.wake = true;
    if (!on_print_status) {
        d.modal = mode == CompletionAlertMode::ALERT;
        d.toast = mode == CompletionAlertMode::NOTIFICATION;
    }
    return d;
}

bool should_turn_heaters_off(bool ended_in_error, bool firmware_owns_error_heaters) {
    return ended_in_error && !firmware_owns_error_heaters;
}

PreparingExitAction decide_preparing_exit_action(PreparingExit reason) {
    PreparingExitAction action;
    switch (reason) {
    case PreparingExit::Confirmed:
    case PreparingExit::Superseded:
        // A print is running - ours, or the one that superseded ours. Say
        // nothing and leave the heaters alone.
        break;
    case PreparingExit::EndedByPrinter:
        // The printer's terminal state reaches the completion observer, which
        // reports it; the printer's own end gcode owns the heaters.
        break;
    case PreparingExit::Cancelled:
        action.notify_cancelled = true;
        action.cool_down = true;
        break;
    case PreparingExit::Failed:
    case PreparingExit::TimedOut:
        action.notify_failure = true;
        action.cool_down = true;
        break;
    }
    return action;
}

CompletionStats build_completion_stats(int duration_secs, int estimated_secs, int total_layers,
                                       int filament_mm) {
    CompletionStats out;
    out.duration = format::duration_padded(duration_secs) + " " + lv_tr("elapsed");
    if (estimated_secs > 0) {
        out.estimate = std::string("est") + " " + format::duration_padded(estimated_secs);
    }
    out.layers =
        ui::format_layer_count(total_layers > 0 ? static_cast<uint32_t>(total_layers) : 0U);
    if (filament_mm > 0) {
        out.filament =
            format::format_filament_length(static_cast<double>(filament_mm)) + " " + lv_tr("used");
    }
    return out;
}

// The completion modal currently on screen, if any. Only one can be up: all
// three outcomes share print_completion_modal and it is shown from one place,
// so a single handle is enough where the fault registry needs a vector.
static lv_obj_t* s_completion_modal = nullptr;

// Drop the handle whenever the dialog dies by ANY route — the user's OK, a
// backdrop tap, ESC, our own dismissal, teardown. A freed address can be
// reused by a later allocation, so a stale handle could eventually name an
// unrelated live widget and we would "dismiss" that instead.
static void forget_completion_modal(lv_event_t* e) {
    if (static_cast<lv_obj_t*>(lv_event_get_target(e)) == s_completion_modal) {
        s_completion_modal = nullptr;
    }
}

// A completion modal is a statement about the job that just ended. Starting
// another job makes that statement false, so the dialog has outlived its
// condition and belongs off the screen — the user should not have to dismiss
// the last print's result to watch the next one begin.
static void dismiss_completion_modal_for_new_print() {
    lv_obj_t* dialog = s_completion_modal;
    if (!dialog) {
        return;
    }
    auto& stack = ::ModalStack::instance();
    lv_obj_t* backdrop = stack.backdrop_for(dialog);
    // No backdrop = already acknowledged and gone. Exiting = acknowledged a
    // frame ago and still animating out. Neither needs dismissing again.
    if (!backdrop || stack.is_exiting(backdrop)) {
        return;
    }
    // External, not Programmatic: this is not the dialog's caller closing it.
    ::Modal::hide(dialog, ::ModalCloseReason::External);
    spdlog::info("[PrintComplete] New print started - dismissed stale completion modal");
}

static void show_rich_completion_modal(PrintJobState state, const char* filename) {
    init_completion_subjects();

    auto& printer_state = get_printer_state();

    // Get print stats (wall-clock elapsed including prep time)
    int duration_secs = lv_subject_get_int(printer_state.print_state().get_print_elapsed_subject());
    int total_layers =
        lv_subject_get_int(printer_state.print_state().get_print_layer_total_subject());
    int estimated_secs = printer_state.print_state().get_estimated_print_time();
    int filament_mm =
        lv_subject_get_int(printer_state.print_state().get_print_filament_used_subject());

    spdlog::debug("[PrintComplete] Stats: duration={}s, estimated={}s, layers={}, filament={}mm",
                  duration_secs, estimated_secs, total_layers, filament_mm);

    // Determine icon and title based on state
    const char* icon_src = "check_circle";
    const char* icon_variant = "success";
    const char* title = "Print Complete";

    switch (state) {
    case PrintJobState::COMPLETE:
        icon_src = "check_circle";
        icon_variant = "success";
        title = "Print Complete";
        break;
    case PrintJobState::CANCELLED:
        icon_src = "cancel";
        icon_variant = "warning";
        title = "Print Canceled";
        break;
    case PrintJobState::ERROR:
        icon_src = "alert";
        icon_variant = "error";
        title = "Print Failed";
        break;
    default:
        break;
    }

    // Set all subjects BEFORE showing modal so XML bindings resolve immediately
    lv_subject_copy_string(&s_title_subject, lv_tr(title));
    lv_subject_copy_string(&s_filename_subject, filename);

    const CompletionStats stats =
        build_completion_stats(duration_secs, estimated_secs, total_layers, filament_mm);

    lv_subject_copy_string(&s_duration_subject, stats.duration.c_str());
    lv_subject_copy_string(&s_layers_subject, stats.layers.c_str());

    if (!stats.estimate.empty()) {
        lv_subject_copy_string(&s_estimate_subject, stats.estimate.c_str());
    }
    lv_subject_set_int(&s_has_estimate_subject, stats.estimate.empty() ? 0 : 1);

    if (!stats.filament.empty()) {
        lv_subject_copy_string(&s_filament_subject, stats.filament.c_str());
    }
    lv_subject_set_int(&s_has_filament_subject, stats.filament.empty() ? 0 : 1);

    // Show modal - XML bind_text and bind_flag_if_eq resolve from subjects above
    lv_obj_t* dialog = helix::ui::modal_show("print_completion_modal");

    if (!dialog) {
        spdlog::error("[PrintComplete] Failed to create print_completion_modal");
        return;
    }

    s_completion_modal = dialog;
    // DECLARATIVE_OK: LV_EVENT_DELETE cleanup has no declarative equivalent.
    lv_obj_add_event_cb(dialog, forget_completion_modal, LV_EVENT_DELETE, nullptr);

    // Icon src/variant must be set imperatively (no XML binding support for icon properties)
    lv_obj_t* icon_widget = lv_obj_find_by_name(dialog, "status_icon");
    if (icon_widget) {
        helix::ui::icon::set_source(icon_widget, icon_src);
        helix::ui::icon::set_variant(icon_widget, icon_variant);
    }

    // Celebrate successful prints with confetti (respects animations setting)
    if (state == PrintJobState::COMPLETE &&
        DisplaySettingsManager::instance().get_animations_enabled()) {
        lv_obj_t* confetti = ui_confetti_create(lv_layer_top());
        if (confetti) {
            ui_confetti_burst(confetti, 100);
            spdlog::debug("[PrintComplete] Confetti burst for successful print");
        }
    }

    spdlog::debug("[PrintComplete] Showing rich completion modal: {} ({})", title, filename);
}

// Callback for print state changes - triggers completion notifications
static void on_print_state_changed_for_notification(lv_observer_t* observer,
                                                    lv_subject_t* subject) {
    (void)observer;
    // Both halves of the transition come from PrinterPrintState, which computes
    // it once. This module used to keep its own previous-state variable and an
    // arming latch; the latch is unnecessary now because the published previous
    // value starts at Idle, so booting straight into a terminal state reads as
    // Idle -> Complete and correctly does not notify.
    (void)subject; // the lifecycle subject; read through the typed accessor
    const auto lifecycle = get_printer_state().print_state().get_print_lifecycle();
    // PRINT_STATE_CAST_OK: the PREVIOUS lifecycle has no typed accessor, and
    // this transition check needs the prior value; the prev subject is
    // PrintState-typed by construction, so the pairing is not in question.
    const auto prev_lifecycle = static_cast<PrintState>(
        lv_subject_get_int(get_printer_state().print_state().get_print_lifecycle_prev_subject()));

    spdlog::debug("[PrintComplete] Lifecycle: {} -> {}", static_cast<int>(prev_lifecycle),
                  static_cast<int>(lifecycle));

    const auto outcome = static_cast<PrintOutcome>(
        lv_subject_get_int(get_printer_state().print_state().get_print_outcome_subject()));

    // Take the previous job's result down as soon as a new one is committed.
    // Level, not edge, is deliberate: the handle is cleared on the dialog's
    // death, so once it has been taken down these calls are no-ops.
    if (started_new_job(lifecycle)) {
        dismiss_completion_modal_for_new_print();
    }

    // A fault dialog the last job left up describes a job that is over. Edge,
    // not level: a fault raised once this job began belongs to it and stays.
    if (began_new_job(prev_lifecycle, lifecycle)) {
        helix::ui::dismiss_fault_modals("New print started");
    }

    if (should_notify_print_ended(prev_lifecycle, lifecycle, outcome)) {
        // The terminal job state still drives which message and sound are used.
        // RAW_PRINT_STATE_OK: terminal-outcome formatting is about what the
        // printer reported, and the outcome enum derives from it directly.
        const auto current = get_printer_state().print_state().get_print_job_state();
        // Get filename from PrinterState and format for display
        const char* raw_filename =
            lv_subject_get_string(get_printer_state().print_state().get_print_filename_subject());
        std::string resolved_filename =
            (raw_filename && raw_filename[0]) ? resolve_gcode_filename(raw_filename) : "";
        std::string display_name =
            !resolved_filename.empty() ? get_job_display_name(resolved_filename) : "Unknown";

        // Cleanup temp files - delete .helix_temp/modified_* files after print ends
        // Do this before anything else so it happens regardless of notification settings
        if (raw_filename && raw_filename[0]) {
            cleanup_helix_temp_file(raw_filename);
        }

        // Play sound for terminal state (independent of CompletionAlertMode —
        // sound respects its own sounds_enabled toggle via SoundManager::play())
        switch (current) {
        case PrintJobState::COMPLETE:
            SoundManager::instance().play("print_complete", SoundPriority::EVENT);
            break;
        case PrintJobState::ERROR:
            SoundManager::instance().play("error_alert", SoundPriority::EVENT);
            break;
        case PrintJobState::CANCELLED:
            SoundManager::instance().play("print_cancelled", SoundPriority::EVENT);
            break;
        default:
            break;
        }

        // Check if user is on print status panel
        lv_obj_t* print_status_panel = get_global_print_status_panel().get_panel();
        bool on_print_status = helix::nav::is_in_stack(print_status_panel);

        auto mode = AudioSettingsManager::instance().get_completion_alert_mode();

        spdlog::debug("[PrintComplete] Print {} - on_print_status={}, mode={}",
                      (current == PrintJobState::COMPLETE)    ? "complete"
                      : (current == PrintJobState::CANCELLED) ? "cancelled"
                                                              : "failed",
                      on_print_status, static_cast<int>(mode));

        const CompletionAlertDecision alert =
            decide_completion_alert(current == PrintJobState::ERROR, mode, on_print_status);
        if (alert.wake) {
            if (auto* dm = DisplayManager::instance()) {
                dm->wake_display();
            }
        }

        if (should_turn_heaters_off(
                current == PrintJobState::ERROR,
                get_printer_state().profile_state().firmware_owns_error_heaters())) {
            // Proactively turn off heaters on print error to prevent
            // indefinite heating (Klipper doesn't auto-off on error)
            if (auto* mgr = get_moonraker_manager()) {
                if (auto* client = mgr->client()) {
                    spdlog::info("[PrintComplete] Turning off heaters after print error");
                    client->gcode_script("TURN_OFF_HEATERS");
                }
            }
        }

        if (alert.toast) {
            ToastSeverity severity = (current == PrintJobState::COMPLETE) ? ToastSeverity::SUCCESS
                                                                          : ToastSeverity::WARNING;
            std::string message = std::string("Print ") +
                                  ((current == PrintJobState::COMPLETE) ? "complete" : "canceled") +
                                  ": " + display_name;
            // Empty for a completed print (decide_print_stop_reason).
            const char* reason = lv_subject_get_string(
                get_printer_state().print_state().get_print_stop_reason_subject());
            if (reason && *reason) {
                message += std::string(" - ") + reason;
            }
            ToastManager::instance().show(severity, message.c_str(), 5000);
        } else if (alert.modal) {
            show_rich_completion_modal(current, display_name.c_str());
        } else {
            spdlog::debug("[PrintComplete] No toast or modal (on_print_status={}, mode={})",
                          on_print_status, static_cast<int>(mode));
        }
    }
}

ObserverGuard init_print_completion_observer() {
    // Initialize subjects early so XML bindings are available when modal is shown
    init_completion_subjects();

    spdlog::debug("[PrintComplete] Observer registered, awaiting first Moonraker update");
    return ObserverGuard(get_printer_state().print_state().get_print_lifecycle_subject(),
                         on_print_state_changed_for_notification, nullptr);
}

namespace {

void apply_preparing_exit(PreparingExit reason) {
    const PreparingExitAction action = decide_preparing_exit_action(reason);

    if (action.notify_cancelled) {
        NOTIFY_INFO(lv_tr("Print canceled"));
    } else if (action.notify_failure) {
        NOTIFY_ERROR(lv_tr("Print did not start"));
    }

    if (!action.cool_down) {
        return;
    }

    // A pre-start block heats to print temperature. With no print to own that
    // heat, drop it. Routed through TemperatureController because it is the
    // single authority for heater targets (lint-enforced); a raw gcode send
    // would bypass its bookkeeping. Toast suppressed - the notification above
    // already told the user what happened.
    if (auto* temps = get_temperature_controller()) {
        helix::SendOptions opts;
        opts.toast = false;
        temps->set_target(HeaterType::Nozzle, 0.0, opts);
        temps->set_target(HeaterType::Bed, 0.0, opts);
        spdlog::info("[PrintComplete] Start ended as {} - heaters dropped",
                     preparing_exit_name(reason));
    }
}

void on_preparing_epoch_changed(lv_observer_t*, lv_subject_t* subject) {
    static int s_prev_epoch = 0;
    const int epoch = lv_subject_get_int(subject);
    const int prev = s_prev_epoch;
    s_prev_epoch = epoch;

    // Only a fall to 0 is a retirement; a bump is a new job starting.
    if (epoch != 0 || prev == 0) {
        return;
    }
    apply_preparing_exit(get_printer_state().print_state().last_preparing_exit());
}

} // namespace

ObserverGuard init_preparing_exit_observer() {
    return ObserverGuard(get_printer_state().print_state().get_preparing_epoch_subject(),
                         on_preparing_epoch_changed, nullptr);
}

namespace {

/// Whether @p path (gcodes-relative) sits in the HelixPrint plugin's link
/// directory: `.helix_print`, the one the plugin's status names, or
/// `helix_print`, the visible name its installer sets where Klipper skips
/// dot-directories. The status may not have arrived when the sweep runs.
bool is_plugin_link_path(const std::string& path) {
    const size_t slash = path.find('/');
    if (slash == std::string::npos) {
        return false;
    }
    const std::string top = path.substr(0, slash);
    return gcode::is_plugin_link_dir(top) || top == "helix_print";
}

} // namespace

std::vector<std::string> stale_staged_copies(const std::vector<FileInfo>& files,
                                             const std::string& dir, const ResumeKeep& keep) {
    if (keep.all) {
        return {};
    }
    // A plugin link is a print the plugin still tracks, perhaps the one running
    // now: Moonraker's in-use check names the link, not the copy behind it, and
    // a copy deleted under its link leaves a dangling link that fails every
    // later SDCARD_PRINT_FILE (#2298). Moonraker lists only links whose target
    // exists, and gives no target, so any live link keeps every copy; the
    // plugin removes its own once the print ends.
    const bool live_link = std::any_of(files.begin(), files.end(), [](const FileInfo& f) {
        return !f.is_dir && is_plugin_link_path(f.path);
    });
    if (live_link) {
        return {};
    }
    const std::string prefix = dir + "/";
    double cutoff = 0.0;
    if (keep.keep_within_s > 0.0) {
        // The printer stamped its staged copies; the newest one is its "now".
        // Files elsewhere can carry any mtime (an rsync or Samba copy keeps
        // its source's), so they never set it.
        double newest = 0.0;
        for (const auto& file : files) {
            if (!file.is_dir && file.path.rfind(prefix, 0) == 0) {
                newest = std::max(newest, file.modified);
            }
        }
        cutoff = newest - keep.keep_within_s;
        if (!(cutoff >= kPlausibleCutoffS)) {
            return {};
        }
    }
    std::vector<std::string> stale;
    for (const auto& file : files) {
        if (file.is_dir || file.path.rfind(prefix, 0) != 0) {
            continue;
        }
        // A job started straight from its staged copy (an archive plate) resumes
        // from that copy after a power loss (#2321).
        if (file.path == keep.file || (cutoff > 0.0 && file.modified >= cutoff)) {
            continue;
        }
        stale.push_back(file.path);
    }
    return stale;
}

namespace {

void sweep_staging_dirs(IMoonrakerAPI* api, const ResumeKeep& keep) {
    // Every staging directory: a printer's copies sit in the visible one when
    // its Klipper cannot print from a dot-directory, and either may hold
    // leftovers from before that was known.
    for (const std::string& dir : helix::gcode::staging_dirs()) {
        // Moonraker returns ALL files in root, not just the path requested, so
        // stale_staged_copies() filters the listing by path prefix.
        api->files().list_files(
            "gcodes", dir, false,
            [api, dir, keep](const std::vector<FileInfo>& files) {
                const std::vector<std::string> stale = stale_staged_copies(files, dir, keep);
                if (keep.all) {
                    spdlog::info("[PrintComplete] Keeping staged copies in {}: a power-loss "
                                 "snapshot waits whose file the plugin cannot name",
                                 dir);
                } else if (!keep.file.empty() && keep.file.rfind(dir + "/", 0) == 0) {
                    spdlog::info("[PrintComplete] Keeping {}: a power-loss snapshot resumes "
                                 "from it",
                                 keep.file);
                }
                for (const std::string& path : stale) {
                    // Moonraker's delete_file requires full path including root
                    std::string filepath = "gcodes/" + path;
                    api->files().delete_file(
                        filepath,
                        [filepath]() {
                            spdlog::debug("[PrintComplete] Deleted stale temp file: {}", filepath);
                        },
                        [filepath](const MoonrakerError& err) {
                            spdlog::warn("[PrintComplete] Failed to delete stale temp file {}: {}",
                                         filepath, err.message);
                        });
                }

                if (!stale.empty()) {
                    spdlog::info("[PrintComplete] Cleaning up {} stale temp files from {}",
                                 stale.size(), dir);
                } else {
                    spdlog::debug("[PrintComplete] No stale temp files to clean up in {}", dir);
                }
            },
            [dir](const MoonrakerError& err) {
                // Directory doesn't exist or can't be listed - that's fine
                spdlog::debug("[PrintComplete] No {} directory to clean: {}", dir, err.message);
            });
    }
}

} // namespace

void cleanup_stale_helix_temp_files(IMoonrakerAPI* api) {
    if (!api) {
        spdlog::warn("[PrintComplete] Cannot cleanup stale temp files - API not available");
        return;
    }
    // The HelixPrint plugin's power-loss snapshot names the file its resume
    // reads, which may be a staged copy. Without the plugin there is no such
    // snapshot.
    plr_rpc::request_status(
        *api,
        [api](const PlrPluginStatus& status) {
            ResumeKeep keep;
            keep.file = status.snapshot ? status.snapshot->filename : std::string();
            keep.all = status.resume_unaccounted.value_or(false);
            if (!status.snapshot && !status.resume_unaccounted) {
                // A plugin too old to say whether a snapshot lost its job record:
                // as with no answer at all, only week-old copies go.
                keep.keep_within_s = kStagedKeepUnknownStatusS;
            }
            sweep_staging_dirs(api, keep);
        },
        [api](const MoonrakerError& err) {
            if (err.is_method_not_found()) {
                sweep_staging_dirs(api, ResumeKeep{});
                return;
            }
            // The plugin is there but did not answer: a snapshot may resume from
            // any recent copy, so only old ones go, and the next sweep asks again.
            spdlog::warn("[PrintComplete] Power-loss status unknown ({}); sweeping only staged "
                         "copies older than {} days",
                         err.message, static_cast<int>(kStagedKeepUnknownStatusS / 86400));
            ResumeKeep keep;
            keep.keep_within_s = kStagedKeepUnknownStatusS;
            sweep_staging_dirs(api, keep);
        });
}

} // namespace helix
