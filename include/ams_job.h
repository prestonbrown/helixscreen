// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_job.h
 * @brief One filament operation: what is asked, what a backend answers, how it stands
 *
 * A backend turns a JobRequest into a JobPlan and nothing else. AmsEngineBackend sends the
 * plan, decides when it is over, and shows it; AmsJob holds what is shown.
 */

#pragma once

#include "ams_types.h"

#include <chrono>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace helix {

enum class JobKind : uint8_t {
    Load,
    LoadMeasured,
    Unload,
    Select,
    ChangeTool,
    Park,
    LoadBatch,
    UnloadBatch,
    EjectLane,
    PreloadLane,
    CheckLane,
    BypassOn,
    BypassOff,
    Cancel,
    Recover,
    Reset,
};

/// What the user or a print asked for.
struct JobRequest {
    JobKind kind;
    /// The slot, or the tool for ChangeTool. Unload also takes the unload sentinels
    /// (kActiveHeadSlot, kExternalSpoolSlot, AmsBackend::kClearToolheadSlot).
    int target = -1;
    std::vector<int> slots = {}; ///< LoadBatch and UnloadBatch
};

/// Which word ends a job.
enum class JobEnd : uint8_t {
    Answer,         ///< Klipper's answer to the script
    FirmwareReport, ///< the first busy action the firmware reports takes the job over
};

/// Who tells the user that Klipper rejected the script.
enum class FailureReport : uint8_t {
    Console, ///< GcodeErrorRouter, from the `!!` line
    Backend, ///< the backend's own current_error() dialog; the router stands down
};

/// What the script does to the nozzle heater.
enum class NozzleHeat : uint8_t {
    Untouched,
    LeftOn,         ///< a delayed cooldown follows success; a failure leaves it hot for the retry
    ScriptTurnsOff, ///< its last line turns the heater off, so a failure sends that line
};

/// What to send for a JobRequest, and what is true of it. Plain data: planning one
/// changes nothing, so a menu may plan a job only to learn whether it is offered.
struct JobPlan {
    std::string gcode; ///< one script; Klipper stops it at the first line it rejects
    /// Shown until the firmware says more. IDLE runs the job unseen: it neither shows
    /// as busy nor replaces a job that does.
    AmsAction action = AmsAction::IDLE;
    int target_slot = -1;
    bool home_first = false; ///< G28 first when unhomed; false when the script homes or needs none
    /// The script drives the toolhead or the extruder, so a print refuses it. Read for the kinds
    /// that do not come through run_filament_op(), which has its own print gate.
    bool moves_toolhead = false;
    NozzleHeat heat = NozzleHeat::Untouched;
    JobEnd ends_on = JobEnd::Answer;
    FailureReport failure_report = FailureReport::Console;
    /// The tail of the script that has to run even when the script stops before it.
    /// Each line is its own send, so one that fails does not hold back the next.
    std::vector<std::string> unwind = {};
    const char* detail_key = "";      ///< catalog key shown with the action
    const char* done_event = nullptr; ///< extra event once the job succeeded
};

/// How a job's script ended.
enum class JobOutcome : uint8_t {
    NotSent, ///< no connection, or the homing before it failed: nothing of it ran
    Ran,     ///< Klipper ran all of it, which is not yet proof that filament moved
    Refused, ///< Klipper stopped it, possibly part way
    /// Its answer was lost to a timeout: it ran, or was refused part way. Treated as Ran, but
    /// with the clean-up of Refused. A job on show gets this once Klipper is through the script,
    /// an unseen one at the timeout, so that its end never comes after a newer command's.
    Unanswered,
    Lost, ///< the printer went away; nothing says what ran
};

/// What a backend makes of a job whose script is over.
struct JobVerdict {
    enum class Kind : uint8_t {
        Done,    ///< it worked, as far as the backend can tell
        Stopped, ///< the firmware ended it on purpose: no success, and nothing to report
        Failed,
    };
    Kind kind = Kind::Done;
    std::string why = {}; ///< Failed: shown to the user, already translated

    [[nodiscard]] static JobVerdict stopped() {
        return {Kind::Stopped, {}};
    }
    [[nodiscard]] static JobVerdict failed(std::string why) {
        return {Kind::Failed, std::move(why)};
    }
};

/// How long the firmware may report an action before it counts as stuck.
inline constexpr std::chrono::seconds kDefaultActionBudget{15 * 60};

/**
 * @brief The job under way and what the firmware reports beside it
 *
 * Every call runs under the backend's mutex_. A job always ends: with its answer, with the
 * firmware's report, or with a Klipper restart. Only an action the firmware reports can get
 * stuck.
 */
class AmsJob {
  public:
    using Clock = std::chrono::steady_clock;

    /// Take @p plan as the job shown. Returns its id, 0 for an unseen one.
    uint64_t begin(const JobPlan& plan);
    /// @p failure non-empty shows ERROR, once the firmware reports nothing busy, until the next
    /// job or clear_failure().
    /// False when a newer job, a report or a restart already ended @p id. An unseen job
    /// (id 0) always ends, and only its failure is kept.
    bool end(uint64_t id, std::string failure = {});
    /// The firmware's own action. @p token is whatever it says that tells one occurrence of
    /// the action from the next.
    void report(AmsAction action, const std::string& token, Clock::time_point now);
    /// True once, when a reported action outlives @p budget: it reads ERROR until the
    /// firmware reports a different action or token.
    bool expire(std::chrono::seconds budget, Clock::time_point now);
    /// Klipper restarted: nothing it was running still is.
    void forget();
    void clear_failure();

    /// @p id is still the job shown, or is an unseen one.
    [[nodiscard]] bool current(uint64_t id) const {
        return id == 0 || (id == id_ && script_out_);
    }
    [[nodiscard]] AmsAction shown() const;
    /// A script of ours holds Klipper's queue, so anything sent now waits behind it.
    [[nodiscard]] bool running() const {
        return script_out_;
    }
    [[nodiscard]] AmsAction reported() const {
        return reported_;
    }
    [[nodiscard]] int target_slot() const {
        return target_slot_;
    }
    [[nodiscard]] const std::string& failure() const {
        return failure_;
    }

  private:
    uint64_t id_ = 0;
    AmsAction pending_ = AmsAction::IDLE;
    AmsAction reported_ = AmsAction::IDLE;
    JobEnd ends_on_ = JobEnd::Answer;
    bool script_out_ = false;
    bool stuck_ = false;
    int target_slot_ = -1;
    std::string failure_;
    std::string token_;
    Clock::time_point reported_since_{};
};

} // namespace helix
