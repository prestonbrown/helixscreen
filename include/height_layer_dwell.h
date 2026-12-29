// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file height_layer_dwell.h
 * @brief When a layer number derived from commanded Z may be shown.
 *
 * Pure logic: no LVGL, no clock of its own. Commanded Z equals the layer
 * height only while the nozzle prints. Travel moves lift it, and a start
 * sequence or tool change can hold it lifted for a minute and purge there. Two
 * readings tell printing apart from all of those, on any firmware:
 *
 *  - the file position moves on. A macro is a single line of the file, so the
 *    position stands still for as long as the macro runs, purge included;
 *  - filament is fed. A travel or a parked head feeds none.
 *
 * Only an interval with both counts as printing, and Z means nothing in any other.
 */

#include <algorithm>
#include <utility>

namespace helix {

/// How long printing must go on away from the shown layer before the number
/// moves, in seconds of print time. Longer than one frame, because the end of a
/// macro's purge and the file's next line can share a frame.
inline constexpr double kHeightLayerDwellSeconds = 1.5;

/// One status reading.
struct HeightLayerSample {
    double clock_s = 0.0;       ///< print time
    double file_position = 0.0; ///< any unit that grows along the file
    double filament_mm = 0.0;   ///< filament used by the print
    int layer = 0;              ///< the layer commanded Z sits on
};

/// What the rule remembers between readings. Reset per print.
struct HeightLayerTracker {
    bool have_last = false;
    HeightLayerSample last;
    int candidate = 0; ///< lowest layer printed since since_s; 0 when none waits
    double since_s = 0.0;
};

/**
 * @brief The layer to show after one reading.
 *
 * @param shown the layer displayed now, 0 when Z has given none for this print
 *
 * Printing at the shown layer drops a waiting candidate. A lift only ever
 * raises Z, so the lower end of an interval is where it printed, and the lowest
 * layer seen while waiting is the one to show. A Z that keeps rising (spiral
 * vase) therefore moves the number on instead of restarting the wait.
 */
[[nodiscard]] inline int track_height_layer(HeightLayerTracker& tracker,
                                            const HeightLayerSample& now, int shown) {
    if (tracker.have_last && now.clock_s == tracker.last.clock_s) {
        return shown; // same print_stats reading, or paused
    }
    const HeightLayerSample before = tracker.last;
    const bool printed = tracker.have_last && now.file_position > before.file_position &&
                         now.filament_mm > before.filament_mm;
    tracker.last = now;
    tracker.have_last = true;
    if (!printed) {
        return shown;
    }
    const int layer = std::min(before.layer, now.layer);
    if (layer == shown) {
        tracker.candidate = 0;
        return shown;
    }
    if (tracker.candidate == 0) {
        tracker.candidate = layer;
        tracker.since_s = now.clock_s;
        return shown;
    }
    tracker.candidate = std::min(tracker.candidate, layer);
    if (now.clock_s - tracker.since_s < kHeightLayerDwellSeconds) {
        return shown;
    }
    return std::exchange(tracker.candidate, 0);
}

} // namespace helix
