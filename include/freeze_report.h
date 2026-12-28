// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>
#include <string>
#include <vector>

/**
 * @file freeze_report.h
 * @brief A file that says where the UI was stuck, for a freeze the user can only
 *        end by stopping the app.
 *
 * The in-memory log ring dies with the process. The report is written while the app
 * is stuck and stays on the printer; a debug bundle carries it as `freeze_report`, and
 * the next launch asks once whether to send one (ui_freeze_question.h).
 */

namespace helix::freeze_report {

/// One thread as /proc shows it. Empty strings where the kernel says nothing.
struct ThreadPlace {
    std::string state; ///< state letter: S waiting, R running, D in the kernel
    std::string wchan;
};

struct Freeze {
    std::string what; ///< "main loop stopped", "frames not reaching the screen"
    uint32_t stalled_ms = 0;
    std::string host_state;         ///< the platform's view of the app's window
    ThreadPlace loop_thread;        ///< the thread that runs the main loop
    ThreadPlace process_thread;     ///< the process's first thread, Android's UI thread
    std::vector<std::string> stack; ///< the loop thread's frames, innermost first
    std::string log_tail;
};

/// The report's text. `when` is the UTC time it is written at.
std::string compose(const Freeze& freeze, const std::string& when);

/// Compose and write to path(), replacing an earlier report, and note that nobody was
/// asked about it yet. Any thread.
bool save(const Freeze& freeze);

/// Whether a saved freeze has not been asked about.
bool unasked();

/// Strikes the saved freeze off as asked about. False when there was none to strike
/// off, or the note could not be removed.
bool mark_asked();

/// Where the report lives: the user config directory, which outlives the process.
std::string path();

/// The saved report, or empty when there is none.
std::string load();

/**
 * @brief Read another thread's call stack, innermost frame first.
 *
 * Signals `tid` and unwinds in the handler, so a thread blocked in a wait answers
 * and then goes back to waiting. Each frame reads "libmain.so+0x1a2b (symbol)".
 * Empty when the thread does not take the signal within a second, or on a platform
 * where this is not known to be safe (see HELIX_HAS_STACK_CAPTURE). Not for the calling
 * thread. Callers wait for each other.
 */
std::vector<std::string> capture_stack(int tid);

/**
 * @brief Decides when a live main loop has stopped getting frames to the screen.
 *
 * A single failed present is normal while the platform takes the surface away. A
 * run of failures with no good frame between them is a picture frozen for good.
 */
class PresentFailureWatch {
  public:
    static constexpr uint32_t kReportAfterMs = 10000;

    /// Feed one presented frame. True once per run of failures, on the frame that
    /// finds it has lasted kReportAfterMs.
    bool frame(bool failed, uint32_t now_ms) {
        if (!failed) {
            failing_ = false;
            reported_ = false;
            return false;
        }
        if (!failing_) {
            failing_ = true;
            since_ms_ = now_ms;
        }
        if (reported_ || now_ms - since_ms_ < kReportAfterMs) {
            return false;
        }
        reported_ = true;
        return true;
    }

    /// Forget the run under way. Frames either side of a time in the background are
    /// not one run: nothing was presented in between.
    void reset() {
        failing_ = false;
        reported_ = false;
    }

    /// How long the current run of failures has lasted.
    uint32_t failing_ms(uint32_t now_ms) const {
        return failing_ ? now_ms - since_ms_ : 0;
    }

  private:
    uint32_t since_ms_ = 0;
    bool failing_ = false;
    bool reported_ = false;
};

} // namespace helix::freeze_report
