// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ui_observer_guard.h"

#include "completion_alert_mode.h"
#include "moonraker_types.h"
#include "print_job_ref.h"
#include "print_lifecycle_state.h"

#include <string>
#include <vector>

// Forward declarations

namespace helix {
class IMoonrakerAPI;

/**
 * @brief Initialize print completion notification system
 *
 * Registers an observer on PrinterState's print_lifecycle subject that
 * triggers toast or modal notifications when prints complete, are cancelled,
 * or fail. Uses SettingsManager to determine notification mode.
 *
 * @return ObserverGuard that manages the observer's lifetime
 */
ObserverGuard init_print_completion_observer();

/**
 * @brief Observe a preparing job ending without a print
 *
 * Separate from the completion observer because it fires on a different signal:
 * a start can die while print_stats still describes the PREVIOUS job, so no
 * terminal transition ever happens and the completion path cannot see it.
 */
ObserverGuard init_preparing_exit_observer();

/**
 * @brief Whether a lifecycle transition means a print the user was watching ended
 *
 * `Printing`/`Paused` -> terminal is the ordinary case. `Preparing` -> terminal
 * is accepted only when @p outcome is not NONE, and the distinction is the whole
 * point of the third parameter:
 *
 *  - A print that dies INSIDE `PRINT_START` never passes through `Printing`. A
 *    live phase outranks the job state, so the lifecycle holds at `Preparing`
 *    while print_stats already says printing, then jumps straight to the
 *    terminal value when the phase clears. The preparing-exit observer cannot
 *    cover it either: the preparing job was retired as `Confirmed` the moment
 *    the printer took the job. Without this, a Klipper fault in `PRINT_START` or
 *    a cancel during a long bed mesh was reported by nothing at all.
 *
 *  - A HOST-side block that is abandoned also derives `Preparing` -> terminal,
 *    but from the PREVIOUS job's stale `print_stats` value. `begin_preparing()`
 *    clears `print_outcome`, so that case reads NONE and is correctly silent -
 *    otherwise abandoning a start would announce the last print's completion.
 *    That is the stale-badge report this module's branch began with.
 *
 * @param outcome PrinterState's `print_outcome`, i.e. whether a terminal state
 *                was actually recorded for THIS attempt.
 */
bool should_notify_print_ended(PrintState prev, PrintState current, PrintOutcome outcome);

/**
 * @brief Has a new job started, such that the last one's result is stale?
 *
 * The completion modal is a statement about the job that ended. Committing to
 * another job makes that statement false, so the dialog has outlived its
 * condition and belongs off the screen — the user should not have to dismiss
 * the previous print's result to watch the next one begin.
 *
 * Preparing is the earliest edge the lifecycle offers and is what the user
 * sees the moment they press print; Printing covers a job that reached the
 * plate without the observer seeing Preparing (a resume, or a start observed
 * late). Paused is deliberately absent: pausing does not start a new job, and
 * neither do the terminal states or Idle — dismissing on those would take the
 * result away before it had been read.
 */
[[nodiscard]] bool started_new_job(PrintState lifecycle);

/**
 * @brief Is @p prev -> @p current the moment a new job begins?
 *
 * The edge into Preparing or Printing from a lifecycle with no job running
 * (Idle or a terminal state). Preparing -> Printing and Paused -> Printing
 * continue the same job, so anything raised during it still belongs to it.
 */
[[nodiscard]] bool began_new_job(PrintState prev, PrintState current);

/**
 * @brief What to do when a job stops being prepared
 *
 * A start can die before the printer ever reports a print, so nothing
 * downstream would otherwise notice: print_stats still holds the PREVIOUS job's
 * outcome for the whole window.
 */
struct PreparingExitAction {
    bool notify_failure = false;
    bool notify_cancelled = false;
    /// Drop the heaters. A pre-start block heats to print temperature; if no
    /// print follows, that heat has no owner.
    bool cool_down = false;
};

/**
 * @brief Decide what a preparing-job retirement means for the user
 *
 * Confirmed and Superseded are both "a print is running" - the first ours, the
 * second somebody else's - so neither notifies and neither touches the heaters.
 * Cooling down on Superseded would sabotage the print that just took over.
 */
PreparingExitAction decide_preparing_exit_action(PreparingExit reason);

/// How the end of a print is announced. Sounds and the heater shutdown after an
/// error (should_turn_heaters_off()) happen whatever this says.
struct CompletionAlertDecision {
    bool wake = false;  ///< wake the display
    bool modal = false; ///< show the rich completion modal
    bool toast = false; ///< show the short completion toast
};

/**
 * @brief Decide how the end of a print is announced
 *
 * An error always wakes the display and shows the modal. Otherwise `mode`
 * decides: Off announces nothing, and Notification and Alert wake the display.
 * The print status panel already shows the result, so it gets no toast or
 * modal, but it still wakes: a sleeping panel would otherwise go on showing
 * the print as running until someone touches it.
 */
CompletionAlertDecision decide_completion_alert(bool ended_in_error, CompletionAlertMode mode,
                                                bool on_print_status);

/**
 * @brief Whether the app turns the heaters off as a print ends
 *
 * Only for an error: Klipper leaves the heaters on when a print errors, and a completed or
 * cancelled print's own end gcode sets them. Nothing is sent to a firmware that turns the heaters
 * off itself on an error (PrinterProfileState::firmware_owns_error_heaters()).
 */
[[nodiscard]] bool should_turn_heaters_off(bool ended_in_error, bool firmware_owns_error_heaters);

/**
 * @brief Rendered stat strings for the print-completion modal
 *
 * Optional fields are empty when the underlying value is unknown; the modal
 * binds their visibility off that.
 */
struct CompletionStats {
    std::string duration;
    std::string estimate;
    std::string layers;
    std::string filament;
};

/**
 * @brief Build the completion modal's stat strings
 *
 * Pure: no subjects, no LVGL objects. Every value routes through the shared
 * formatters in ui_format_utils so the modal cannot disagree with the rest of
 * the UI about how a layer count or a filament length reads.
 */
CompletionStats build_completion_stats(int duration_secs, int estimated_secs, int total_layers,
                                       int filament_mm);

/**
 * @brief Clean up stale staged copies on startup
 *
 * Deletes all files in every staging directory on Moonraker
 * (gcode::staging_dirs(): .helix_temp and helix_staging).
 * These are temp files created when modifying G-code for prints.
 * While the HelixPrint plugin's link directory holds a live link, nothing is
 * deleted: the link may be the running print, and Moonraker does not say
 * which copy it points at. The copy the plugin's power-loss snapshot resumes
 * from is kept, and nothing is deleted while the plugin's answer is unknown.
 * Should be called after Moonraker connection is established.
 *
 * @param api IMoonrakerAPI instance to use for file operations
 */
void cleanup_stale_helix_temp_files(IMoonrakerAPI* api);

/// What the HelixPrint plugin's power-loss snapshot needs the sweep to keep.
struct ResumeKeep {
    std::string file; ///< The gcodes-relative file the snapshot resumes from.
    bool all = false; ///< A snapshot waits whose file the plugin cannot name.
    /// When positive, copies modified within this many seconds of the newest
    /// staged copy in the directory are kept: the printer's clock, never the
    /// screen's.
    double keep_within_s = 0.0;
};

/// How far back the sweep keeps staged copies while the plugin's power-loss
/// status cannot be read: a resume from an older copy is not worth a full disk.
inline constexpr double kStagedKeepUnknownStatusS = 7.0 * 24 * 3600;

/// An age cutoff before this (2020-01-01, Unix seconds) says the printer's
/// clock is unset, so the age rule keeps everything.
inline constexpr double kPlausibleCutoffS = 1577836800.0;

/// The staged copies in @p dir (gcodes-relative paths) the startup sweep deletes,
/// from a Moonraker listing of the gcodes root. None while a HelixPrint plugin
/// link is live or @p keep.all; never @p keep.file. With @p keep.keep_within_s,
/// only copies older than that before the directory's newest copy, and none
/// when that cutoff is not plausible.
std::vector<std::string> stale_staged_copies(const std::vector<FileInfo>& files,
                                             const std::string& dir, const ResumeKeep& keep);

} // namespace helix
