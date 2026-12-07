// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix {

/**
 * @brief Print job state (from Moonraker print_stats.state)
 *
 * Represents the state of the current print job as reported by Klipper/Moonraker.
 * This is the canonical enum for print job state throughout HelixScreen.
 *
 * @note Values match the integer print_state_ that MoonrakerClientMock stores;
 *       keep the two in sync.
 */
enum class PrintJobState {
    STANDBY = 0,   ///< No active print, printer idle (Moonraker: "standby")
    PRINTING = 1,  ///< Actively printing (Moonraker: "printing")
    PAUSED = 2,    ///< Print paused (Moonraker: "paused")
    COMPLETE = 3,  ///< Print finished successfully (Moonraker: "complete")
    CANCELLED = 4, ///< Print cancelled by user (Moonraker: "cancelled")
    ERROR = 5      ///< Print failed with error (Moonraker: "error")
};

/**
 * @brief Has the printer taken a job?
 *
 * True for PRINTING and PAUSED: the two wire states reachable only from a job
 * Klipper has accepted. A pause is not a lesser form of idle - the job exists,
 * its clock runs, and `CANCEL_PRINT`/`PAUSE` land on something real.
 *
 * This is the wire-level half of the pair. Ask it when the decision turns on
 * what the PRINTER reports: whether a macro would reach a live job, whether a
 * sibling field like `print_filename` describes a running print, whether a
 * transition to a terminal state ended a real one.
 *
 * @warning NOT the same question as `job_holds_machine(PrintState)`, which also
 *          counts `Preparing`. Preparing is a job the app has committed to and
 *          the printer has not reported, so during a host-side pre-start block
 *          this predicate is false while the toolhead is genuinely moving. Ask
 *          `job_holds_machine()` for "would acting now fight the printer", and
 *          this one for "does the printer hold a job". Several callers depend on
 *          the narrower answer and say so at their call site.
 *
 * The 0/1 subject mirror of this predicate is `print_active`, set from
 * `PrinterPrintState::status_indicates_active_print()`, which asks the same
 * question of a raw status payload and is defined in terms of this function.
 */
constexpr bool printer_has_job(PrintJobState state) {
    return state == PrintJobState::PRINTING || state == PrintJobState::PAUSED;
}

/// True when the printer reports how its last job ended: complete, cancelled or error.
constexpr bool job_has_ended(PrintJobState state) {
    return state == PrintJobState::COMPLETE || state == PrintJobState::CANCELLED ||
           state == PrintJobState::ERROR;
}

/**
 * @brief Terminal outcome of a print job (for UI persistence)
 *
 * Captures how the last print ended. Unlike PrintJobState (which always reflects
 * the current Moonraker state, including STANDBY after completion), PrintOutcome
 * persists the terminal state until a new print starts.
 *
 * This allows the UI to show "Print Complete!" or "Print Cancelled" badges and
 * Reprint buttons even after Moonraker transitions to STANDBY.
 *
 * @note NONE means either no print has occurred, or we're in the middle of a print.
 */
enum class PrintOutcome {
    NONE = 0,      ///< No completed print (printing, or never printed)
    COMPLETE = 1,  ///< Last print finished successfully
    CANCELLED = 2, ///< Last print was cancelled by user
    ERROR = 3      ///< Last print failed with error
};

/**
 * @brief Parse Moonraker print state string to PrintJobState enum
 *
 * Converts Moonraker's print_stats.state string to the corresponding enum.
 * Unknown strings default to STANDBY.
 *
 * @param state_str Moonraker state string (e.g., "printing", "paused")
 * @return Corresponding PrintJobState enum value
 */
PrintJobState parse_print_job_state(const char* state_str);

/**
 * @brief Convert PrintJobState enum to display string
 *
 * Returns a human-readable string for UI display.
 *
 * @param state PrintJobState enum value
 * @return Display string (e.g., "Printing", "Paused")
 */
const char* print_job_state_to_string(PrintJobState state);

} // namespace helix
