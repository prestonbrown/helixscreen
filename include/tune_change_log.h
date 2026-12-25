// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "core/timer_guard.h"
#include "json_fwd.h"
#include "tune_controller.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace helix::tune {

/// One value the user changed: what it was, and what their last change left it at.
template <typename T> struct Change {
    T before{};
    T left{};
};

/// A Z offset the user stepped. The sum of the steps is what gets undone, because heads that
/// re-apply their own offset make an absolute value wrong for the next head.
struct ZChange {
    int moved = 0; ///< microns, all steps together
    int left = 0;  ///< the offset the last step ended on
    int head = -1; ///< the head it was made on; -1 where every head shares the offset
};

/**
 * @brief What the user changed during a print, for Reset to undo
 *
 * A record is good only while the printer still holds `left`. Once anything else sets the value
 * (the print file, a tool change, a resume, another client), undoing it would send a value from
 * another moment of the print, so ChangeTracker::review() drops the record.
 */
struct ChangeLog {
    std::optional<Change<int>> speed;
    std::optional<Change<int>> flow;
    std::map<std::string, Change<float>> pressure_advance; ///< by extruder
    std::optional<ZChange> z;
    std::map<int, ZChange> tool_z; ///< by offset tool

    [[nodiscard]] bool empty() const;

    /// Per-tool Z is left out: a restart cannot tell whether the tool still holds those steps.
    [[nodiscard]] nlohmann::json to_json() const;
    /// Values no print could hold are dropped.
    [[nodiscard]] static ChangeLog from_json(const nlohmann::json& stored);
};

/// The print a stored ChangeLog belongs to.
struct JobStamp {
    std::string filename;
    int64_t started_s = 0; ///< wall clock, seconds
};

/// Whether both are one run of one file, and not the file printed again.
bool same_job(const JobStamp& stored, const JobStamp& now);

/**
 * @brief The running print's ChangeLog, and what is still on its way to the printer
 *
 * Main thread only. attach() follows the print: the log starts empty with each job, ends with it,
 * and comes back from settings when the app restarts in the middle of one.
 *
 * A command can wait behind a heat-up for minutes. Until the printer has answered it and reported
 * the value, the value is unsettled: a different report then says nothing about the record.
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

    /// The speed or flow the printer runs at, or will once it has run the last one sent.
    [[nodiscard]] int speed_now() const;
    [[nodiscard]] int flow_now() const;

    /// Send a value the user picked, remembering @p from, what it replaces.
    void change_speed(IMoonrakerAPI* api, int from, int to);
    void change_flow(IMoonrakerAPI* api, int from, int to);
    void change_pressure_advance(IMoonrakerAPI* api, const std::string& extruder, float from,
                                 float to);

    /// Remember a Z step about to be sent; the caller passes the printer's answer to the result.
    /// @p from is the live offset, @p to where the step ends.
    [[nodiscard]] SendReply note_z(int from, int to);
    [[nodiscard]] SendReply note_tool_z(int offset_tool, int from, int to);

    // What Reset may undo now: nothing where the printer holds something else or, for a value
    // that depends on what else is queued, is still working through our last command.
    [[nodiscard]] std::optional<int> speed_to_restore();
    [[nodiscard]] std::optional<int> flow_to_restore();
    [[nodiscard]] std::optional<Change<float>>
    pressure_advance_to_restore(const std::string& extruder);
    [[nodiscard]] int z_to_undo(); ///< microns moved; 0 for nothing
    [[nodiscard]] int tool_z_to_undo(int offset_tool);

    /// Drop every record the printer no longer holds.
    void review();

    /// Apply @p edit to the log, store it, and tell the open screens.
    template <typename Edit> void edit(Edit&& change) {
        change(log_);
        changed();
    }

    /// Runs after every change to the log or to what is on its way. One listener: the Tune
    /// screens' owner.
    void set_listener(std::function<void()> listener) {
        listener_ = std::move(listener);
    }

  private:
    enum class Value { Speed, Flow, PressureAdvance, Z, ToolZ, Count };

    /// The last command sent for one value, until the printer's report can be trusted again.
    struct Sent {
        enum class Stage {
            Settled,
            Queued,     ///< sent; the answer will say when it ran
            Unanswered, ///< sent, and no answer will come
            Reporting,  ///< it ran, or the printer is free to run it; its report is on the way
        };
        Stage stage = Stage::Settled;
        uint32_t serial = 0;
        int percent = 0; ///< speed and flow only
        /// What a report may read until this settles, for speed, flow and pressure advance: the
        /// value before the first send, and each one sent since. Anything else set it later.
        std::vector<float> ours;
        helix::ui::LvglTimerGuard timer;
    };

    [[nodiscard]] Sent& sent(Value value) {
        return sent_[static_cast<size_t>(value)];
    }
    [[nodiscard]] const Sent& sent(Value value) const {
        return sent_[static_cast<size_t>(value)];
    }
    [[nodiscard]] bool settled(Value value) const {
        return sent(value).stage == Sent::Stage::Settled;
    }
    [[nodiscard]] SendReply expect(Value value);
    [[nodiscard]] SendReply expect(Value value, float reported, float to);
    [[nodiscard]] bool set_elsewhere(Value value, float now, float left) const;
    void on_reply(Value value, uint32_t serial, SendResult result);
    void on_timer(Value value);
    void start_timer(Value value);
    void settle_if_reported(Value value, bool holds);
    void forget(Value value);
    void settle_all();

    void changed();
    void on_job_changed(bool held);
    void schedule_store();
    void store();
    [[nodiscard]] JobStamp stamp() const;

    ChangeLog log_;
    std::string pa_sent_to_; ///< the extruder the last pressure advance went to
    std::array<Sent, static_cast<size_t>(Value::Count)> sent_;
    std::function<void()> listener_;
    ObserverGuard lifecycle_observer_;
    ObserverGuard speed_observer_;
    ObserverGuard flow_observer_;
    ObserverGuard pa_observer_;
    ObserverGuard z_observer_;
    ObserverGuard tool_observer_;
    ObserverGuard tools_version_observer_;
    helix::ui::LvglTimerGuard store_timer_;
    std::string store_key_;  ///< this printer's; the active printer changes before detach()
    bool held_ = false;      ///< a job holds the machine
    bool first_look_ = true; ///< no job has been seen since attach()
    AsyncLifetimeGuard lifetime_;
};

} // namespace helix::tune
