// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_pause_countdown.h
 * @brief The paused filament system's deadline, as the subjects the pause screens show.
 *
 * - ams_pause_countdown: "Heater off in 9:59", then "Idle timeout in 19:50:01"; empty
 *   when nothing counts down.
 * - ams_pause_countdown_shown: 1 while it is non-empty.
 *
 * Follows the backend the AMS screens show, and ticks once a second only while a
 * deadline counts down.
 *
 * @threading Main thread only
 */

#pragma once

namespace helix::ui {

/// Creates the subjects and starts following the AMS state. Safe to call again.
void ams_pause_countdown_init_subjects();

/// Re-reads the backend's deadlines now.
void ams_pause_countdown_refresh();

} // namespace helix::ui
