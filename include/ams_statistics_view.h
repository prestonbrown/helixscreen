// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_statistics_view.h
 * @brief What the statistics screens show, as translated text, from AmsStatistics
 *
 * The decisions (which figures a system has, how a counter reads, what a pause's
 * countdown says) live here so every surface shows them the same way.
 */

#pragma once

#include "ams_statistics.h"

#include <string>
#include <vector>

namespace helix {

/// A counter's translated name, with its scope when it has one: "Cutter blade cuts (extruder1)".
[[nodiscard]] std::string counter_label_text(const MaintenanceCounter& counter);

#if !defined(                                                                                      \
    HELIX_PLATFORM_ESP32) // the Statistics screen is kept off the K-Touch image for size (#1918)
/// One labeled figure.
struct StatisticLine {
    std::string label;
    std::string value;
};

/// The lifetime totals @p stats holds, in display order; a figure the backend
/// does not keep is left out.
[[nodiscard]] std::vector<StatisticLine> statistics_summary_lines(const AmsStatistics& stats);

/// Average seconds per swap for each phase the backend times, "Total" last.
[[nodiscard]] std::vector<StatisticLine> swap_time_lines(const AmsStatistics& stats);

/// One lane's health: its grade when measured, its slip when known, its failures
/// when any. "Not measured" when it holds none of them.
[[nodiscard]] std::string lane_health_text(const LaneHealth& lane);

/// "4001 / 4000" for a counter with a limit, the bare count without one.
[[nodiscard]] std::string counter_value_text(const MaintenanceCounter& counter);

/// The status_pill variant a counter's value shows in: danger over its limit,
/// warning approaching it, muted otherwise.
[[nodiscard]] const char* counter_pill_variant(CounterState state);
#endif // !HELIX_PLATFORM_ESP32

/// "1 over limit", "2 over limit"; empty at 0.
[[nodiscard]] std::string counters_over_text(int over);

/// The toast for counter @p counter crossing its limit: its label, then the
/// backend's advice when it gives one.
[[nodiscard]] std::string counter_over_message(const MaintenanceCounter& counter);

/// The line a paused print shows: "Heater off in 9:59" while the heater is still
/// on, then "Idle timeout in 19:50:01"; empty when nothing counts down.
[[nodiscard]] std::string pause_countdown_text(const PauseCountdown& countdown);

} // namespace helix
