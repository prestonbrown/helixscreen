// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Runs one firmware routine (calibration_routines.h) as a CalibrationStep: its
// actions one after another, each reported through StepContext::progress.
// What needs the screen (a prompt, a power cycle) goes through a
// RoutineHost, so the same step runs on the routine screen and in tests.

#include "async_lifetime_guard.h"
#include "calibration_history_store.h"
#include "calibration_routines.h"
#include "calibration_step.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace helix::calibration {

/// What ScriptedStep needs from the screen running it. Main thread; every
/// callback it is handed runs at most once, on the main thread.
class RoutineHost {
  public:
    virtual ~RoutineHost() = default;
    /// Show @p action's prompt; call @p answered when the owner taps its button.
    virtual void prompt(const RoutineAction& action, std::function<void()> answered) = 0;
    /// Keep @p point so the routine goes on there after this app restarts;
    /// nullopt drops the point kept.
    virtual void keep_resume_point(std::optional<ResumePoint> point) = 0;
    /// Keep whether the firmware waits for this routine's later command
    /// (FirmwareHold), so a later session knows after this app restarts.
    virtual void keep_armed(bool armed, const std::string& routine, size_t variant) = 0;
    /// Whether the firmware waits for @p routine's later command for @p variant,
    /// as kept by this or an earlier session.
    [[nodiscard]] virtual bool firmware_waits_for(const std::string& routine,
                                                  size_t variant) const = 0;
    /// Call @p back once the printer has been powered off and is back.
    virtual void when_printer_back(std::function<void()> back) = 0;
    /// Drop the prompt or wait in flight without calling it.
    virtual void cancel() = 0;
};

/// Whether a printer that was asked for a power cycle is back. A power cycle
/// takes Moonraker down with the printer, so only a lost connection counts as
/// gone: a Klipper or firmware restart alone keeps the connection and never
/// passes. Back is the connection up again with Klipper ready. Main thread.
class PowerCycleLatch {
  public:
    void reset() {
        went_down_ = false;
    }
    /// Feed the printer's state; true once it is back after the connection dropped.
    bool update(bool connected, bool klippy_ready) {
        if (!connected) {
            went_down_ = true;
            return false;
        }
        return went_down_ && klippy_ready;
    }

  private:
    bool went_down_ = false;
};

class ScriptedStep : public CalibrationStep {
  public:
    /// How long one "still busy?" question waits once a command passes its
    /// timeout: an M400 queues behind the command and is answered only after it.
    static constexpr uint32_t kBusyAskMs = 10 * 60 * 1000;

    /// Run @p routine's variant @p variant from action @p start_at (a resume
    /// point's action; 0 from the start).
    ScriptedStep(StepInfo info, Routine routine, size_t variant, RoutineHost& host,
                 size_t start_at = 0);
    ~ScriptedStep() override;

    [[nodiscard]] const StepInfo& info() const override {
        return info_;
    }
    void start(StepContext& ctx) override;
    /// Ends a command Klipper is running with M112 and a firmware restart
    /// (emergency_stop_and_restart); anything else just stops. Drops the
    /// resume point either way.
    void abort() override;
    /// A command this step sent is still running in Klipper.
    [[nodiscard]] bool abort_restarts_firmware() const override;
    /// The firmware waits for a later command of this routine
    /// (FirmwareHold::Arms) that has not gone out: stopping now leaves it
    /// waiting until Klipper restarts.
    [[nodiscard]] bool firmware_armed() const {
        return armed_;
    }
    /// A command passed its timeout and the step is asking Klipper whether it
    /// has finished.
    [[nodiscard]] bool overdue() const {
        return overdue_;
    }

    /// The action running now, as an index into the variant's actions.
    [[nodiscard]] size_t position() const {
        return next_ == 0 ? 0 : next_ - 1;
    }
    [[nodiscard]] const RoutineVariant& variant() const;

  private:
    void run_next();
    void advance();
    void send(const RoutineAction& a);
    void command_done(FirmwareHold hold);
    void ask_if_done(const RoutineAction& a);
    void report(const std::string& phase);
    void fail(std::string why, std::string cause = {});
    void finish(StepOutcome outcome);

    StepInfo info_;
    Routine routine_;
    size_t variant_;
    RoutineHost& host_;
    size_t start_at_;
    /// The action run_next() starts next.
    size_t next_ = 0;
    StepContext* ctx_ = nullptr;
    /// A Gcode action is waiting for Klipper's answer.
    bool gcode_in_flight_ = false;
    bool overdue_ = false;
    bool armed_ = false;
    /// When the command in flight went out.
    std::chrono::steady_clock::time_point sent_at_{};
    helix::AsyncLifetimeGuard lifetime_;
};

} // namespace helix::calibration
