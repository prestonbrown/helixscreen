// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Runs one firmware routine (calibration_routines.h) as a CalibrationStep: its
// actions one after another, each reported through StepContext::progress.
// What needs the screen (a prompt, a power cycle, a save) goes through a
// RoutineHost, so the same step runs on the routine screen and in tests.

#include "async_lifetime_guard.h"
#include "calibration_history_store.h"
#include "calibration_routines.h"
#include "calibration_run.h"
#include "calibration_step.h"

#include <functional>
#include <memory>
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
    /// Call @p back once Klipper has gone down and come back ready.
    virtual void when_printer_back(std::function<void()> back) = 0;
    /// SAVE_CONFIG and the restart it brings: @p saved or @p failed, once.
    virtual void save_config(std::function<void()> saved,
                             std::function<void(std::string)> failed) = 0;
    /// Drop the prompt, wait or save in flight without calling it.
    virtual void cancel() = 0;
};

/// Whether a printer that was asked for a power cycle is back: it must first
/// be seen gone (the connection or Klipper down), then up again, so the
/// still-connected moment the request is made in never counts. Main thread.
class PowerCycleLatch {
  public:
    void reset() {
        went_down_ = false;
    }
    /// Feed the printer's state; true once it is up after having gone down.
    bool update(bool up) {
        if (!up) {
            went_down_ = true;
            return false;
        }
        return went_down_;
    }

  private:
    bool went_down_ = false;
};

class ScriptedStep : public CalibrationStep {
  public:
    /// Run @p routine's variant @p variant from action @p start_at (a resume
    /// point's action; 0 from the start). @p busy answers WaitIdle.
    ScriptedStep(StepInfo info, Routine routine, size_t variant, RoutineHost& host,
                 std::unique_ptr<PrinterBusyWatch> busy, size_t start_at = 0);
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

    /// The action running now, as an index into the variant's actions.
    [[nodiscard]] size_t position() const {
        return next_ == 0 ? 0 : next_ - 1;
    }
    [[nodiscard]] const RoutineVariant& variant() const;

  private:
    void run_next();
    void advance();
    void report(const std::string& phase);
    void fail(std::string why, std::string cause = {});
    void finish(StepOutcome outcome);

    StepInfo info_;
    Routine routine_;
    size_t variant_;
    RoutineHost& host_;
    std::unique_ptr<PrinterBusyWatch> busy_;
    size_t start_at_;
    /// The action run_next() starts next.
    size_t next_ = 0;
    StepContext* ctx_ = nullptr;
    /// A Gcode action is waiting for Klipper's answer.
    bool gcode_in_flight_ = false;
    /// A WaitIdle action is waiting for Klipper to finish.
    bool waiting_idle_ = false;
    helix::AsyncLifetimeGuard lifetime_;
};

} // namespace helix::calibration
