// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file ui_freeze_question.h
 * @brief After a freeze: "Your screen froze. Send a debug bundle?", at the next start
 *
 * A freeze only writes a file (freeze_report.h). Nothing leaves the printer until
 * someone taps Send here, and each saved freeze is asked about at most once.
 */

namespace helix::ui::freeze_question {

struct Conditions {
    bool klippy_ready = false; ///< and with it, whether a print runs is known
    bool printing = false;     ///< a job holds the machine
    bool screen_busy = false;  ///< a dialog, an overlay, the setup wizard or the lock screen
};

/// Called at launch. With a freeze nobody was asked about, waits for a quiet moment.
void start();

/// One look, every few seconds. Asks when two in a row allow it: the first after
/// Klipper gets ready can come before the print's own state. True once there is
/// nothing left to wait for.
bool poll(const Conditions& now);

} // namespace helix::ui::freeze_question
