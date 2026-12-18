// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix {

/// The phases of one filament swap a backend times. A backend leaves a phase it
/// does not time as nullopt.
enum class SwapPhase : uint8_t {
    PreUnload,
    FormTip,
    Unload,
    PostUnload,
    PreLoad,
    Load,
    Purge,
    PostLoad,
    Total,
};
inline constexpr size_t kSwapPhaseCount = 9;

/// Average seconds per swap, per phase (index by SwapPhase).
using SwapPhaseSeconds = std::array<std::optional<double>, kSwapPhaseCount>;

/// How well one lane loads and unloads, from the backend's own lifetime counts.
struct LaneHealth {
    int lane = -1; ///< Global slot index
    std::optional<int64_t> loads;
    std::optional<int64_t> unloads;
    std::optional<int64_t> load_failures;
    std::optional<int64_t> unload_failures;
    std::optional<int64_t> pauses;
    /// Slippage as a percentage of the distance moved; needs an encoder.
    std::optional<double> load_slip_pct;
    std::optional<double> unload_slip_pct;
    /// 0..1 from the backend's own measure; nullopt until measured.
    std::optional<double> quality;
};

/// Grades for LaneHealth::quality, on Happy Hare's console scale.
enum class LaneQualityGrade : uint8_t {
    Unknown,
    Perfect,
    Great,
    Good,
    Marginal,
    Degraded,
    Poor,
    Terrible,
};
#if HELIX_HAS_AMS_STATISTICS
[[nodiscard]] LaneQualityGrade grade_lane_quality(std::optional<double> quality);
/// Untranslated name of @p grade (TR_NOOP), for lv_tr().
[[nodiscard]] const char* lane_quality_grade_name(LaneQualityGrade grade);
#endif

/// A wear counter with an optional service limit (cutter blade, servo, motor time).
struct MaintenanceCounter {
    std::string
        id; ///< Backend key, e.g. "cutter_blade"; what IAmsStatistics::reset_counter() takes
    std::string label; ///< Display name, untranslated
    /// What the counter belongs to when the system keeps one per part ("extruder1");
    /// empty for the only one.
    std::string scope;
    int64_t count = 0;
    std::optional<int64_t> limit;
    /// Count from which the counter reads as approaching its limit.
    std::optional<int64_t> warn_from;
    /// Over the limit means count > limit (true) or count >= limit (false).
    bool limit_exclusive = true;
    std::string
        warning; ///< The backend's own advice, e.g. "Inspect/replace filament cutting blade"
    bool pauses_print = false;
    bool resettable = false;
};

enum class CounterState : uint8_t { NoLimit, Ok, Approaching, Over };
#if HELIX_HAS_AMS_STATISTICS
[[nodiscard]] CounterState classify_counter(const MaintenanceCounter& counter);
#endif

/// The filament system's lifetime statistics as its backend stores them.
struct AmsStatistics {
    bool available = false; ///< False: the backend keeps none, or none has arrived yet
    std::optional<int64_t> total_swaps;
    std::optional<int64_t> total_loads;
    std::optional<int64_t> total_unloads;
    std::optional<int64_t> load_errors;
    std::optional<int64_t> unload_errors;
    std::optional<int64_t> total_pauses;
    std::optional<double> paused_seconds;
    std::optional<int64_t> swaps_since_incident;
    std::optional<int64_t> swaps_since_incident_record;
    SwapPhaseSeconds average_swap_seconds{};
    std::vector<LaneHealth> lanes;
    std::vector<MaintenanceCounter> counters;
};

#if HELIX_HAS_AMS_STATISTICS
/// How many of @p stats' counters are over their limit.
[[nodiscard]] int counters_over_limit(const AmsStatistics& stats);

/// Ids of the counters over their limit in @p now that were not over in @p before:
/// the crossings a live update shows. None when @p before held no statistics yet,
/// as on connect, where a counter already over is no crossing.
[[nodiscard]] std::vector<std::string> counters_newly_over(const AmsStatistics& before,
                                                           const AmsStatistics& now);
#endif

#if HELIX_HAS_PAUSE_COUNTDOWN
/// Deadlines a paused filament system holds, as whole seconds left when asked.
struct PauseCountdown {
    std::optional<int> heater_off_s;   ///< Until the paused extruder's heater goes off
    std::optional<int> idle_timeout_s; ///< Until Klipper's idle timeout fires
};

/// Whole seconds left from seconds-until-deadline @p left, rounded up; nullopt once the
/// deadline has passed, so a firmware slow to clear it never shows a countdown stuck at 0:00.
[[nodiscard]] std::optional<int> whole_seconds_left(std::optional<double> left);

/// The line a paused print shows: "Heater off in 9:59" while the heater is still
/// on, then "Idle timeout in 19:50:01"; empty when nothing counts down.
[[nodiscard]] std::string pause_countdown_text(const PauseCountdown& countdown);
#endif

} // namespace helix
