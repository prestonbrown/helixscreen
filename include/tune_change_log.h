// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/observer_guard.h"
#include "core/timer_guard.h"
#include "json_fwd.h"

#include <functional>
#include <map>
#include <optional>
#include <string>

namespace helix::tune {

/**
 * @brief What the user changed from this screen during a print, and what each value was before
 *
 * Reset puts back exactly this. Speed, flow and pressure advance keep the value they had before
 * the first change. A Z offset keeps the sum of the steps instead: heads that re-apply their own
 * offset at pickup make an absolute value wrong for the next head.
 */
class ChangeLog {
  public:
    void note_speed(int before_pct);
    void note_flow(int before_pct);
    void note_pressure_advance(const std::string& extruder, float before_k);
    void note_z(int delta_microns);
    void note_tool_z(int offset_tool, int delta_microns);

    [[nodiscard]] std::optional<int> speed_before() const {
        return speed_before_;
    }
    [[nodiscard]] std::optional<int> flow_before() const {
        return flow_before_;
    }
    [[nodiscard]] std::optional<float> pressure_advance_before(const std::string& extruder) const;
    /// Microns the user's steps moved the machine-wide offset; 0 when nothing is left to undo.
    [[nodiscard]] int z_moved() const {
        return z_moved_;
    }
    [[nodiscard]] int tool_z_moved(int offset_tool) const;

    void forget_speed() {
        speed_before_.reset();
    }
    void forget_flow() {
        flow_before_.reset();
    }
    void forget_pressure_advance(const std::string& extruder) {
        pa_before_.erase(extruder);
    }
    /// The Z changes stand: a save took them, or Reset undid them.
    void forget_z() {
        z_moved_ = 0;
        tool_z_moved_.clear();
    }
    void forget_machine_z() {
        z_moved_ = 0;
    }
    void forget_tool_z(int offset_tool) {
        tool_z_moved_.erase(offset_tool);
    }

    [[nodiscard]] bool empty() const;

    /// Per-tool Z is left out: a restart cannot tell whether the tool still holds those steps.
    [[nodiscard]] nlohmann::json to_json() const;
    [[nodiscard]] static ChangeLog from_json(const nlohmann::json& stored);

  private:
    std::optional<int> speed_before_;
    std::optional<int> flow_before_;
    std::map<std::string, float> pa_before_;
    int z_moved_ = 0;
    std::map<int, int> tool_z_moved_;
};

/// The print a stored ChangeLog belongs to.
struct JobStamp {
    std::string filename;
    int elapsed_s = 0;      ///< print_stats.total_duration
    int z_live_microns = 0; ///< the live offset the steps ended on
};

/// Whether the print running now is the one @p stored was taken in: the same file, no earlier in
/// it.
bool same_job(const JobStamp& stored, const JobStamp& now);

/**
 * @brief The running print's ChangeLog
 *
 * Main thread only. attach() follows the print: the log starts empty with each job, ends with it,
 * and comes back from settings when the app restarts in the middle of one.
 */
class ChangeTracker {
  public:
    static ChangeTracker& instance();
    ~ChangeTracker();

    void attach();
    void detach();

    [[nodiscard]] const ChangeLog& log() const {
        return log_;
    }

    /// Apply @p edit to the log, store it, and tell the open screens.
    template <typename Edit> void edit(Edit&& change) {
        change(log_);
        changed();
    }

    /// Runs after every change to the log. One listener: the Tune screens' owner.
    void set_listener(std::function<void()> listener) {
        listener_ = std::move(listener);
    }

  private:
    void changed();
    void on_job_changed(bool held);
    void schedule_store();
    void store();
    [[nodiscard]] JobStamp stamp() const;

    ChangeLog log_;
    std::function<void()> listener_;
    ObserverGuard lifecycle_observer_;
    helix::ui::LvglTimerGuard store_timer_;
    bool held_ = false;      ///< a job holds the machine
    bool first_look_ = true; ///< no job has been seen since attach()
};

} // namespace helix::tune
