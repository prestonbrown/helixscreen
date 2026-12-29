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
#include <vector>

namespace helix {

enum class JobKind : uint8_t {
    Load,
    LoadMeasured,
    LoadBatch,
    Unload,
    UnloadBatch,
    Eject,
    Select,
    ChangeTool,
    Park,
    Cancel,
    Recover,
    Reset,
    BypassOn,
    BypassOff,
};

/// What the user or a print asked for.
struct JobRequest {
    JobKind kind;
    /// The slot, or the tool for ChangeTool. Unload also takes the unload sentinels
    /// (kActiveHeadSlot, kExternalSpoolSlot, AmsBackend::kClearToolheadSlot).
    int target = -1;
    std::vector<int> slots = {}; ///< LoadBatch and UnloadBatch, never empty
    int head = -1;               ///< Load: the head the user picked, -1 for where the slot feeds
};

/// Who tells the user that Klipper rejected a job's script.
enum class RefusalReport : uint8_t {
    Both,    ///< the job's ERROR, beside whatever the console line brings up
    Console, ///< the firmware's own coded line; ERROR shows just long enough to count as a failure
    Job,     ///< the job's ERROR; the console line brings up nothing of its own
};

/// What to send for a JobRequest, and what is true of it. Plain data: planning one
/// changes nothing, so a menu may plan a job only to learn whether it is offered.
struct JobPlan {
    /// One script; Klipper stops it at the first line it rejects. Empty for a job that is ours
    /// alone: it ends as run with nothing sent.
    std::string gcode;
    /// Shown until the script is over. IDLE runs the job unseen: it neither shows as busy
    /// nor replaces a job that does.
    AmsAction action = AmsAction::IDLE;
    int target_slot = -1;
    const char* done_event = nullptr; ///< extra event once Klipper has run all of the script
    /// A busy action the firmware reports is a phase of this script, so it shows in place of
    /// `action`, and ends with the script.
    bool firmware_phases = false;
    /// With firmware_phases: the firmware ends what it reports by itself. A busy action it still
    /// reports goes on after the script, and an error it reports shows during it.
    bool firmware_ends = false;
    /// The nozzle may cool a while after the script is over. After a failed one it stays hot, so a
    /// retry needs no reheat (AmsErrorBridge cancels a cooldown still pending for the same reason).
    bool nozzle_done = false;
    /// The Klipper extruder nozzle_done speaks of. Empty is the active one, which will do where
    /// one nozzle serves every slot.
    std::string heater;
    /// Refused while anything is under way.
    bool needs_idle = false;
    /// The toolhead has to be homed: the engine homes it first when it is not. A homing that
    /// fails ends the job with nothing of it sent.
    bool home_first = false;
    /// The last line turns the nozzle off. A script Klipper stops never gets there, so the
    /// engine sends that line itself, unless a print holds the printer.
    bool ends_nozzle_off = false;
    /// For Cancel: it also frees the screen from a job of ours, though it waits behind that
    /// job's script. Without it Cancel is not offered while one runs.
    bool frees_screen = false;
    /// How many operations the script strings together. Its answer may take that much longer.
    int operations = 1;
    /// What the script's last lines put back. Klipper has no try/finally, so when the script may
    /// have stopped short each is sent again, as a command of its own.
    std::vector<std::string> unwind;
    RefusalReport refusal_report = RefusalReport::Both;
    /// A script that goes ahead of gcode on its own, for firmware that can refuse it and still
    /// answer ok. The backend's send_job() sends gcode only once it has seen this one take effect.
    std::string first;
    int first_head = -1;    ///< with `first`: the head first_lane has to feed before gcode may go
    std::string first_lane; ///< with `first`: the firmware's name of the lane both scripts name
};

/// How a job's script ended.
enum class JobOutcome : uint8_t {
    NotSent, ///< nothing of it reached Klipper
    Ran,     ///< Klipper ran all of it
    Refused, ///< Klipper stopped it, possibly part way
    /// Its answer was lost to a timeout, and nothing says how it went. A job on show gets
    /// this only once Klipper is through the script.
    Unanswered,
    Lost, ///< the printer went away; nothing says what ran
};

/// What became of a job, for firmware that knows more than Klipper's answer says.
struct JobVerdict {
    enum class Kind : uint8_t {
        Done,    ///< as the outcome says
        Stopped, ///< ended early on purpose, or nobody knows how: idle, with no error
        Failed,  ///< ERROR with `why`, whatever Klipper answered
    };
    Kind kind = Kind::Done;
    std::string why; ///< for Failed
};

/// How long the firmware may report one action before it counts as stuck.
inline constexpr std::chrono::seconds kDefaultActionBudget{15 * 60};

/**
 * @brief The job under way and what the firmware reports beside it
 *
 * Every call runs under the backend's mutex_. A job always ends: with its answer, or with a
 * Klipper restart. Only an action the firmware reports can get stuck.
 */
class AmsJob {
  public:
    using Clock = std::chrono::steady_clock;

    /// Take @p plan as the job shown. Returns its id, 0 for an unseen one.
    uint64_t begin(const JobPlan& plan);
    /// End job @p id. A refused or unsent job shows ERROR with @p why until the next job, ours
    /// or the firmware's own, or clear_failure(); an empty @p why shows none, for a caller that
    /// already has the reason. False when a restart or a newer job already ended @p id; an unseen
    /// job always ends.
    bool end(uint64_t id, JobOutcome outcome, const std::string& why = {});
    /// Apply what the backend makes of the job that just ended.
    void settle(const JobVerdict& verdict);
    /// The firmware says itself whether what runs now stopped short.
    void mark_stopped(bool stopped) {
        stopped_ = stopped;
    }
    /// The same failure in other words.
    void reword_failure(const std::string& why) {
        failure_ = why;
    }
    /// The firmware's own action, and the slot it is working toward. @p word is what the
    /// firmware calls the action, where several of its words read as one: another word ends a
    /// stuck action.
    void report(AmsAction action, int target_slot = -1, const std::string& word = {});
    /// The firmware has reported the same action for @p budget with no job of ours running.
    /// Never for a pause, which waits on the user.
    [[nodiscard]] bool overdue(std::chrono::seconds budget) const;
    /// The reported action shows ERROR with @p why until the firmware reports another, a new
    /// job begins, or clear_failure().
    void give_up(const std::string& why);
    /// Klipper restarted: nothing it was running still is.
    void forget();
    /// The user let go of the running job: it no longer shows as busy or keeps another from
    /// starting. Its answer still ends it, unless a newer job began.
    void let_go();
    /// Job @p id is the one running and nobody let go of it, so a script of it still unsent may go.
    [[nodiscard]] bool wants(uint64_t id) const {
        return id == 0 || (id == id_ && running());
    }
    void clear_failure();

    /// Our own job first (or the firmware's phase of it), then a failure once the firmware
    /// reports nothing busy, then whatever the firmware reports.
    [[nodiscard]] AmsAction shown() const;
    /// A script of ours holds Klipper's queue, so anything sent now waits behind it.
    [[nodiscard]] bool running() const {
        return pending_ != AmsAction::IDLE && !let_go_;
    }
    [[nodiscard]] AmsAction reported() const {
        return reported_;
    }
    /// The running job's slot, else the one the firmware works toward; -1 without either.
    [[nodiscard]] int target_slot() const {
        return running() ? target_slot_ : stuck_ ? -1 : reported_slot_;
    }
    [[nodiscard]] bool stuck() const {
        return stuck_;
    }
    [[nodiscard]] const std::string& failure() const {
        return failure_;
    }
    /// The last operation ended with nothing to say it succeeded (a restart, a lost printer),
    /// though no error shows.
    [[nodiscard]] bool stopped() const {
        return stopped_;
    }

  private:
    friend struct AmsJobTestAccess;

    uint64_t id_ = 0;
    AmsAction pending_ = AmsAction::IDLE;
    AmsAction reported_ = AmsAction::IDLE;
    int target_slot_ = -1;
    int reported_slot_ = -1;
    bool firmware_phases_ = false;
    bool firmware_ends_ = false;
    bool stopped_ = false;
    bool stuck_ = false;
    bool let_go_ = false;
    std::string failure_;
    std::string word_;
    Clock::time_point since_{}; ///< when the reported action began
};

} // namespace helix
