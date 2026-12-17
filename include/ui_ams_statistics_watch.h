// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_statistics_watch.h
 * @brief Subjects for the filament system's statistics and pause deadlines.
 *
 * Follows the backend the AMS screens show:
 * - ams_statistics_available: 1 while it keeps statistics.
 * - ams_counters_over, ams_counters_over_text: maintenance counters past their limit.
 * - ams_pause_countdown, ams_pause_countdown_shown: "Heater off in 9:59" while a pause
 *   counts down, ticking once a second only then.
 *
 * A counter that crosses its limit while watched raises one warning toast. One
 * already over when the backend appears (connect, reload, printer switch) does not.
 *
 * @threading Main thread only
 */

#pragma once

namespace helix::ui {

/// Creates the subjects and starts following the AMS state. Safe to call again.
void ams_statistics_watch_init_subjects();

/// Re-reads the backend's statistics and deadlines now.
void ams_statistics_watch_refresh();

} // namespace helix::ui
