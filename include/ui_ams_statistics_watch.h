// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_ams_statistics_watch.h
 * @brief The over-limit toast: follows the filament system's statistics.
 *
 * A counter that crosses its limit while watched raises one warning toast. One
 * already over when the backend appears (connect, reload, printer switch) does not.
 * A new backend is asked to fetch its statistics.
 *
 * @threading Main thread only
 */

#pragma once

#if HELIX_HAS_AMS_STATISTICS

namespace helix::ui {

/// Starts following the AMS state, forgetting what was seen before. Safe to call again.
void ams_statistics_watch_start();

/// Re-reads the backend's statistics now.
void ams_statistics_watch_refresh();

} // namespace helix::ui

#endif // HELIX_HAS_AMS_STATISTICS
