// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

/**
 * @file print_time_model.h
 * @brief How long this printer's jobs really take, fitted from its own history.
 *
 * A job has two clocks. Klipper's print clock starts at the first extrusion, so
 * total_duration - print_duration is the start (heating, homing, leveling) plus
 * any pause, and print_duration is the printing. The slicer misses each in its
 * own way: it knows nothing of the start, and is off on the printing by a fixed
 * part and a proportional one.
 *
 * Pure logic: no LVGL, no Config, no threads.
 */

namespace helix {

class PrintTimeModel {
  public:
    /// One past job, as Moonraker's history tells it
    struct Job {
        std::string filename;
        double start_time = 0.0;     ///< Unix timestamp
        double end_time = 0.0;       ///< Unix timestamp, 0 when unknown
        double print_duration = 0.0; ///< Seconds on the print clock
        double total_duration = 0.0;
        double slicer_estimate = 0.0; ///< Seconds, 0 when the file had none
        double bed_target = 0.0;      ///< First-layer bed temperature, 0 when unknown
        bool completed = false;
    };

    /// A start this app timed itself: when preparation ended and how long it
    /// took, any block the app ran ahead of the job included
    struct TimedStart {
        int64_t ended_at = 0;
        int seconds = 0;
    };

    /// Completed jobs needed before printing time is corrected; a start is
    /// learned from the first one
    static constexpr size_t kMinJobs = 3;
    /// Newest completed jobs the fit reads
    static constexpr size_t kMaxJobs = 30;

    /// A model that knows nothing: print_seconds() returns its input.
    PrintTimeModel() = default;

    /// @param jobs in any order; unfinished ones only tell how warm the bed was
    ///        left and how much preparation ran on the print clock
    [[nodiscard]] static PrintTimeModel fit(std::vector<Job> jobs,
                                            const std::vector<TimedStart>& starts = {});

    /**
     * @brief Seconds of printing a slicer estimate comes to on this printer
     *
     * Excludes the preparation that runs on the print clock (a purge after the
     * first extrusion) as far as the timed starts show it: start_seconds()
     * holds it, and so does a start this app timed. Below the shortest job
     * learned from, the correction shrinks in proportion.
     *
     * @return @p slicer_seconds itself when nothing was learned or it is not positive
     */
    [[nodiscard]] int print_seconds(int slicer_seconds) const;

    /**
     * @brief Seconds a start takes, from the most similar ones in history
     *
     * @param bed_climb Degrees the bed still has to heat; nullopt when its
     *        target is unknown, which takes the median of every start
     * @return nullopt when nothing was learned
     */
    [[nodiscard]] std::optional<float> start_seconds(std::optional<float> bed_climb) const;

    /// Real printing seconds per slicer second
    [[nodiscard]] double scale() const {
        return scale_;
    }

  private:
    double scale_ = 1.0;
    double offset_s_ = 0.0;
    double shortest_s_ = 0.0;            ///< Shortest slicer estimate learned from
    double prep_on_print_clock_s_ = 0.0; ///< Preparation after the first extrusion

    struct Start {
        std::optional<float> bed_climb; ///< Degrees; nullopt when the job named no bed target
        float seconds = 0.0f;           ///< To the first extrusion
    };
    std::vector<Start> starts_; ///< Newest first
};

/// The connected printer's model, from PrintHistoryManager; one that knows
/// nothing without it. Main thread only.
[[nodiscard]] const PrintTimeModel& active_time_model();

} // namespace helix
