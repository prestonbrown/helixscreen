// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "core/observer_guard.h"
#include "moonraker_types.h"
#include "print_job_ref.h"
#include "print_lifecycle_state.h"

#include <string>
#include <vector>

namespace helix {
class IMoonrakerAPI;

/// Whether the print status screen is on the navigation stack. The UI installs
/// it; with none installed the user counts as not watching.
using PrintStatusShownQuery = bool (*)();

/// Install @p query and return the previous one. Not synchronized: the UI installs
/// it during static initialization, before any print can end.
PrintStatusShownQuery set_print_status_shown_query(PrintStatusShownQuery query);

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
 *    a cancel during a long bed mesh is reported by nothing at all.
 *
 *  - A HOST-side block that is abandoned also derives `Preparing` -> terminal,
 *    but from the PREVIOUS job's stale `print_stats` value. `begin_preparing()`
 *    clears `print_outcome`, so that case reads NONE and is correctly silent -
 *    otherwise abandoning a start would announce the last print's completion.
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
 * @brief Should the "print is starting" sound play on this transition?
 *
 * Connecting to a printer that is already printing looks like a new job, but
 * its clock is past the first seconds: @p elapsed_s is print_stats.total_duration,
 * which PrinterPrintState writes before it moves the lifecycle.
 */
[[nodiscard]] bool should_play_print_start(PrintState prev, PrintState current, int elapsed_s);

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
