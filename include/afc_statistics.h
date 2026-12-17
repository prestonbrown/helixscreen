// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_statistics.h"
#include "json_fwd.h"

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace helix::afc {

/// AFC's `tool_cut_threshold` when its config sets none.
inline constexpr int64_t kDefaultToolCutThreshold = 10000;

/// What AFC's statistics are read against, from its config and lanes.
struct StatisticsContext {
    int64_t cut_threshold = kDefaultToolCutThreshold; ///< `[AFC] tool_cut_threshold`
    /// Each lane's name and global slot index.
    std::vector<std::pair<std::string, int>> lanes;
};

/// AFC's lifetime statistics from the Moonraker database namespace `afc_stats`
/// (AFC_stats.py, AFC_extruder.py, AFC_lane.py). Per extruder:
/// `<extruder>.cut.{cut_total_since_changed, ...}` and its toolchange counts
/// (`<extruder>.change_count` for the first extruder, `<extruder>.cut` for the
/// others, the top-level `cut` / `toolchange_count` before AFC moved them);
/// `error_stats`, `average_time` and `<lane>.load_count`. Each extruder's blade
/// is a counter against the cut threshold: approaching 1000 cuts before it, over at it.
[[nodiscard]] AmsStatistics read_statistics(const nlohmann::json& afc_stats,
                                            const StatisticsContext& context);

/// The AFC_CHANGE_BLADE command that resets blade counter @p id; empty for an id
/// that names no extruder AFC can be told about.
[[nodiscard]] std::string counter_reset_gcode(const std::string& id);

/// Counters reset on the printer whose zeroed count AFC has not yet written to
/// afc_stats (it queues that write to a background thread): id -> the count cleared.
using PendingResets = std::map<std::string, int64_t>;

/// Shows each counter in @p pending at 0 while @p stats still reads the count the
/// reset cleared or more; once it reads less, AFC has written the reset and the
/// entry is dropped.
void hold_pending_resets(AmsStatistics& stats, PendingResets& pending);

} // namespace helix::afc
