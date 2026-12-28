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
#include "core/operation_timeout_guard.h"
#include "save_config_restart.h"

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
    /// Call @p back once the printer is proven to have restarted after the
    /// power cycle the routine asked for (PowerCycleLatch, then
    /// rebooted_since_request()).
    virtual void when_printer_back(std::function<void()> back) = 0;
    /// The connection session now (PrinterNetworkState::klippy_epoch()).
    [[nodiscard]] virtual uint64_t connection_session() const = 0;
    /// Call @p back once the connection is up in a session after
    /// @p session_at_send with Klipper ready live: a command sent in that
    /// session lost its answer with the connection.
    virtual void when_reconnected(uint64_t session_at_send, std::function<void()> back) = 0;
    /// A print owns the machine now, so nothing that moves it may go out.
    [[nodiscard]] virtual bool job_holds_machine() const = 0;
    /// Drop the prompt or wait in flight without calling it.
    virtual void cancel() = 0;
};

/// Whether a printer asked for a power cycle is back: the connection must
/// drop, then Klipper must report ready again live in a later connection
/// session (@p epoch past the one it was asked in), not from a state cached
/// across the drop. A WiFi drop or a Moonraker restart passes this too, so
/// the host then asks the uptime (rebooted_since_request()). Main thread.
class PowerCycleLatch {
  public:
    /// Start watching: @p epoch is the connection session the request was made in.
    void reset(uint64_t epoch) {
        went_down_ = false;
        asked_epoch_ = epoch;
    }
    /// Feed the printer's state; true once it is back.
    bool update(bool connected, bool ready_live, uint64_t epoch) {
        if (!connected) {
            went_down_ = true;
            return false;
        }
        return went_down_ && ready_live && epoch > asked_epoch_;
    }

  private:
    bool went_down_ = false;
    uint64_t asked_epoch_ = 0;
};

/// Whether the printer's host rebooted after the power cycle was asked for:
/// its uptime (Moonraker's machine.proc_stats system_uptime) is shorter than
/// the time since. A WiFi drop or a Moonraker restart leaves it longer.
[[nodiscard]] inline bool rebooted_since_request(double system_uptime_s,
                                                 double seconds_since_request) {
    return system_uptime_s >= 0.0 && system_uptime_s < seconds_since_request;
}

class ScriptedStep : public CalibrationStep {
  public:
    /// How long one "still busy?" question waits once a command passes its
    /// timeout: an M400 queues behind the command and is answered only after it.
    static constexpr uint32_t kBusyAskMs = 10 * 60 * 1000;
    /// How long a save may take, Klipper's restart included.
    static constexpr uint32_t kSaveTimeoutMs = 3 * 60 * 1000;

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
    /// The firmware answered a PositionedGcode with its waits_reply and has
    /// not finished since: it waits for the command again until Klipper
    /// restarts.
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
    /// Save what the actions so far staged, unless a print then holds the machine.
    void save_config();
    /// An action after the one running writes the config.
    [[nodiscard]] bool saves_later() const;
    void send(const RoutineAction& a, bool keep_listening = false);
    void command_done(const RoutineAction& a);
    void command_lost(const RoutineAction& a, bool connection_lost);
    /// Ask @p a's prompt (an owner's hand move, or Continue after a power
    /// cycle) and go on once tapped, unless a print then holds the machine.
    void ask_then_go_on(const RoutineAction& a);
    void listen_for(const RoutineAction& a);
    void stop_listening();
    void ask_if_done(const RoutineAction& a);
    void report(const std::string& phase, double fraction = 0.0, const std::string& detail = {});
    /// Read @p a's progress range from the printer's config; until it answers
    /// the source's fallback range stands.
    void load_progress_range(const RoutineAction& a);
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
    /// The API of the run, kept past ctx_ so a listener is always unregistered.
    IMoonrakerAPI* api_ = nullptr;
    /// A Gcode action is waiting for Klipper's answer.
    bool gcode_in_flight_ = false;
    bool overdue_ = false;
    /// The command in flight lost its answer with the connection.
    bool answer_lost_ = false;
    bool armed_ = false;
    /// What the firmware said about the command in flight: its waits_reply,
    /// its done_reply, an error ("!!") line.
    bool waits_reply_seen_ = false;
    bool done_reply_seen_ = false;
    std::string error_line_;
    /// The action in flight's progress range, and how far through it the
    /// console lines have said it is (never backward).
    ProgressRange progress_range_;
    double progress_fraction_ = 0.0;
    /// The PositionedGcode in flight is the send after the firmware's waits_reply.
    bool resent_ = false;
    /// The notify_gcode_response handler listening for it, or empty.
    std::string reply_handler_;
    /// The connection session the command in flight went out in.
    uint64_t session_at_send_ = 0;
    /// When the command in flight went out.
    std::chrono::steady_clock::time_point sent_at_{};
    /// The SaveConfig action's save, followed across the restart it causes.
    helix::ui::SaveConfigWatch save_;
    OperationTimeoutGuard save_timeout_;
    helix::AsyncLifetimeGuard lifetime_;
};

} // namespace helix::calibration
