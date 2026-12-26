// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_engine_backend.h
 * @brief The engine under a filament backend
 *
 * A backend answers questions about its firmware; the engine acts. Each `*_locked` hook runs
 * with mutex_ held, reads members, and returns plain data. A hook never locks, sends, emits an
 * event, or repeats a check the engine makes: started, busy, slot range, dryer limits.
 *
 * Every call that acts, every hook and every answer runs on the main thread. mutex_ is for
 * the readers on other threads. The engine releases it before anything is sent or emitted.
 *
 * What the engine decides for its backends:
 *  - state changes when Klipper has run a command, never when it was sent;
 *  - a timeout is not an end: the job goes on until Klipper is through the script;
 *  - one job at a time: a second one is refused, not queued behind it;
 *  - a job Klipper rejects ends in AmsAction::ERROR with Klipper's words;
 *  - an edit shows and is recorded at once, and goes back whole when the printer rejects it;
 *  - temperatures only our record holds are laid over every repaint of the lane;
 *  - a script that failed before turning the nozzle off leaves it off all the same;
 *  - a dryer cycle is over only once its own stop has run.
 *
 * Design and the parts still to come: docs/devel/plans/2026-12-26-filament-engine.md.
 */

#pragma once

#include "ams_dryer.h"
#include "ams_edit_undo.h"
#include "ams_job.h"
#include "ams_lane_plan.h"
#include "ams_subscription_backend.h"
#include "ams_tag_reading.h"
#include "dryer_summary.h"

#include <any>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace helix {

namespace printer {
class SlotRegistry;
}

/// What an error answer says about the script it answers. nullopt: Klipper may still be
/// running it, so nothing has ended (a timeout).
[[nodiscard]] std::optional<JobOutcome> job_outcome_of(const MoonrakerError& err);

/// Decides what happens when the user acts. Here belongs what a job, an edit, a dryer cycle or
/// a setting is and how it ends; how a command reaches the printer and what a lane's record
/// holds belong to AmsSubscriptionBackend.
class AmsEngineBackend : public AmsSubscriptionBackend {
  public:
    using AmsSubscriptionBackend::AmsSubscriptionBackend;

    /// Recover and Reset reach the printer while an operation is stuck, so neither asks for
    /// idle.
    AmsError recover() final;
    AmsError reset() final;
    [[nodiscard]] bool recover_available() const final;
    [[nodiscard]] bool reset_available() const final;
    /// False while a script of ours runs: Klipper would read the cancel only after it.
    [[nodiscard]] bool can_cancel_operation() const override;
    /// Drops the failure a job left on show. Sends nothing.
    AmsError clear_fault(int slot_index) override;
    [[nodiscard]] bool failure_reported_by_firmware() const final;
    void on_klipper_restarted() override;
    AmsError enable_bypass() override;
    AmsError disable_bypass() final;

    [[nodiscard]] AmsSystemInfo get_system_info() const final;
    void refresh_translated_texts() override;

    AmsError apply_user_edit(int slot_index, const SlotInfo& edited) override;
    void repaint_slot_from_lane(int slot_index) override;

    // Dryer, reached through EngineDryer
    [[nodiscard]] DryerInfo dryer_info_of(int unit) const;
    AmsError start_dryer(DryingRequest request);
    /// A new target or length for the running cycle; a negative one stays as it is.
    AmsError update_dryer(DryingRequest request);
    AmsError stop_dryer(int unit);
    /// Stops @p gates and leaves the rest of the cycle running; the frames say what still heats.
    AmsError stop_dryer_gates(int unit, const std::vector<int>& gates);

    /// What the tag of the spool in @p slot_index states, from tag_readings_.
    [[nodiscard]] std::optional<helix::ams::TagReading> tag_reading(int slot_index) const final;

  protected:
    // What a backend writes

    /// Turn @p want into @p plan, or say why not. The answer for a kind the firmware has no
    /// command for is not_offered(want). Changes nothing: the engine also asks this to learn
    /// whether a control is offered.
    [[nodiscard]] virtual AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const = 0;

    /// @p want is taken as the job on show, and nothing of it is sent yet. For what a backend
    /// follows of a job beside its answer.
    virtual void on_job_started_locked(const JobRequest& want, const JobPlan& plan) {
        (void)want;
        (void)plan;
    }

    /// @p want runs unseen and nothing of it is sent yet. For what has to be in place before
    /// Klipper reads the script.
    virtual void on_unseen_job_locked(const JobRequest& want, const JobPlan& plan) {
        (void)want;
        (void)plan;
    }

    /// What became of a job whose script is over, asked before on_job_ended_locked().
    [[nodiscard]] virtual JobVerdict judge_job_locked(const JobPlan& plan, JobOutcome outcome) {
        (void)plan;
        (void)outcome;
        return {};
    }

    /// Sends a job's script, homing first where the plan asks for it. @p not_sent hears of a
    /// homing that failed.
    virtual AmsError send_job(const JobPlan& plan, helix::SharedCallback<void()> ran,
                              helix::SharedCallback<void(const MoonrakerError&)> failed,
                              helix::SharedCallback<void(const MoonrakerError&)> not_sent);

    /// Load also takes kExternalSpoolSlot, which names no slot of the unit.
    [[nodiscard]] virtual bool loads_external_spool_locked() const {
        return false;
    }

    /// A job is over, and nothing has shown that yet: the place for state only the end of the
    /// script settles.
    virtual void on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) {
        (void)kind;
        (void)plan;
        (void)outcome;
    }

    /// How long the firmware may report @p action before it reads as stuck.
    [[nodiscard]] virtual std::chrono::seconds action_budget(AmsAction action) const {
        (void)action;
        return helix::kDefaultActionBudget;
    }

    /// What get_system_info() answers, for a backend that keeps part of it elsewhere.
    [[nodiscard]] virtual AmsSystemInfo system_info_locked() const {
        return system_info_;
    }

    /// How @p edited, made on a slot that reads @p before, is stored.
    [[nodiscard]] virtual helix::ams::EditPlan
    plan_edit_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) const = 0;

    /// The edit of @p slot_index is accepted and not yet on the lane. For what the backend
    /// keeps beside the lane and has to move ahead of the send, since the firmware's echo can
    /// beat Klipper's answer. Returns what puts it back when the edit is refused (main thread,
    /// without mutex_), or nothing.
    [[nodiscard]] virtual std::function<void()>
    on_edit_started_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) {
        (void)slot_index;
        (void)before;
        (void)edited;
        return {};
    }

    /// The tool @p edited gives the lane, moved in @p slots at once. Returns what puts both lanes'
    /// tools back, for on_edit_started_locked(), or nothing when the edit moves none. The backend
    /// that keeps @p slots sends the mapping with the edit.
    [[nodiscard]] std::function<void()>
    map_tool_with_edit_locked(helix::printer::SlotRegistry& slots, int slot_index,
                              const SlotInfo& before, const SlotInfo& edited);

    /// Writes an accepted edit to the lane's record. A backend whose firmware holds part of the
    /// spool leaves that part to the firmware's echo.
    virtual void record_edit_locked(int slot_index, const SlotInfo& edited) {
        persist_user_record_locked(slot_index, edited);
    }

    /// Sends @p command from EditPlan, as G-code unless a backend's printer takes something
    /// else. @p refused runs on the main thread, without mutex_, when the printer answers with
    /// an error.
    virtual AmsError send_edit(int slot_index, const std::string& command,
                               helix::SharedCallback<void(const MoonrakerError&)> refused);

    /// The firmware takes a slot's nozzle temperature from an edit and states it back, so the
    /// record's never stands over it.
    [[nodiscard]] virtual bool firmware_holds_nozzle_temp_locked() const {
        return false;
    }

    /// The dryer in @p unit as the firmware reports it, nullopt when there is none.
    [[nodiscard]] virtual std::optional<DryerInfo> dryer_locked(int unit) const {
        (void)unit;
        return std::nullopt;
    }
    /// The command for @p request, already inside the dryer's limits and asking for nothing
    /// DryerInfo says it cannot do. Also sent to change a running cycle where
    /// DryerInfo::supports_live_temp and supports_live_duration are both set.
    [[nodiscard]] virtual AmsError dryer_start_gcode_locked(const DryingRequest& request,
                                                            std::string& gcode) const {
        (void)request;
        (void)gcode;
        return AmsErrorHelper::not_supported("Dryer");
    }
    [[nodiscard]] virtual AmsError dryer_stop_gcode_locked(int unit, std::string& gcode) const {
        (void)unit;
        (void)gcode;
        return AmsErrorHelper::not_supported("Dryer");
    }
    /// The command for a new target alone, where DryerInfo::supports_live_temp is set and
    /// supports_live_duration is not.
    [[nodiscard]] virtual AmsError dryer_retarget_gcode_locked(int unit, float temp_c,
                                                               std::string& gcode) const {
        (void)unit;
        (void)temp_c;
        (void)gcode;
        return AmsErrorHelper::not_supported("Dryer");
    }
    /// The command that stops @p gates only, where DryerInfo::supports_gate_selection is set.
    [[nodiscard]] virtual AmsError dryer_stop_gates_gcode_locked(int unit,
                                                                 const std::vector<int>& gates,
                                                                 std::string& gcode) const {
        (void)unit;
        (void)gates;
        (void)gcode;
        return AmsErrorHelper::not_supported("Dryer");
    }
    /// @p unit now counts as heating for @p start, which ran or may have, or without one as
    /// off, since a stop ran. For what a backend keeps of a cycle beside the frames.
    virtual void on_dryer_settled_locked(int unit, const std::optional<DryingRequest>& start) {
        (void)unit;
        (void)start;
    }

    // What a backend calls

    [[nodiscard]] static AmsError not_offered(const JobRequest& want);

    /// The firmware's action this frame, and the slot it is working toward. Call it last in a
    /// frame that rebuilt system_info_: it writes the action, the target slot and a standing
    /// failure's text there. @p word as in AmsJob::report().
    void report_action_locked(AmsAction action, int target_slot = -1, const std::string& word = {});
    /// Shows ERROR for an action the firmware has reported past its budget. Runs with every
    /// report and every get_system_info().
    virtual void expire_action_locked();
    /// Takes a job's failure off the status line and off the action.
    void clear_failure_locked();

    /// Lay the lane's sources and the record's temperatures over what a frame just stated.
    void overlay_lane_locked(int slot_index, SlotInfo& slot);
    /// The same on a slot no frame has just rewritten: what earlier paints left goes first.
    void paint_lane_locked(int slot_index, SlotInfo& slot);
    /// Put the temperatures in stated_temps_ on @p slot, none where it has none. For a slot
    /// that keeps its values between frames: what a record painted there goes with the record.
    void show_stated_temps_locked(int slot_index, SlotInfo& slot) const;

    /// What one frame says of @p bay (any stable number the backend keys its bays by), nullopt
    /// when it could not tell. True when a spool was put in: the bay was last seen empty and
    /// holds one now. The first word on a bay is only a baseline.
    [[nodiscard]] bool spool_put_in_locked(int bay, std::optional<bool> present);
    void forget_bays_locked() {
        bay_present_.clear();
    }
    /// Ask whether the lane's record still describes the spool in it. @p material is what the
    /// firmware calls the spool, when that is the doubt. @p confirmed runs on the main thread
    /// if the user keeps the record. Safe with or without mutex_: the question goes out later.
    void offer_same_spool(int slot_index, std::string material = {},
                          std::function<void()> confirmed = {});

    /// One frame's reading of @p unit's dryer. Where the firmware reports only the time left,
    /// the length of a cycle this app did not start is the most time left seen since it began.
    void watch_dryer_locked(int unit, const DryerInfo& reading);
    /// The firmware stopped describing its dryers.
    void forget_dryers_locked() {
        dryer_cycles_.clear();
    }

    /// Send @p gcode for a device action whose value the firmware takes and never reports, and
    /// show @p value for it from then on. A refusal puts the value before it back; a Klipper
    /// restart, which puts the firmware back on its config, drops them all.
    AmsError send_unreported(const std::string& action_id, std::any value,
                             const std::string& gcode);
    void show_sent_values_locked(std::vector<helix::printer::DeviceAction>& actions) const;

    AmsJob job_; ///< Guarded by mutex_
    /// By slot, what the spool's tag states. Guarded by mutex_.
    std::unordered_map<int, helix::ams::TagReading> tag_readings_;
    /// By slot, the nozzle range (min, max) the firmware last stated. Guarded by mutex_.
    std::unordered_map<int, std::pair<int, int>> stated_temps_;

    /// Each runs its job. Overridden by a backend that sequences some of them itself.
    AmsError do_load_filament(int slot_index) override;
    AmsError do_load_filament_measured(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_filament_batch(const std::vector<int>& slots, bool load) override;
    AmsError do_select_slot(int slot_index) override;
    AmsError do_change_tool(int tool_number) override;
    AmsError do_park_active_tool() override;
    AmsError do_cancel() override;
    /// For an eject_lane() that shows as an operation, as one that unloads the toolhead does.
    AmsError run_eject(int slot_index);

    void on_stopped() override;
    [[nodiscard]] SlotInfo* cached_slot_locked(int slot_index) override {
        return system_info_.get_slot_global(slot_index);
    }

    /// An edit of @p slot_index was sent and nothing has answered it yet.
    [[nodiscard]] bool edit_answer_out_locked(int slot_index) const;

  private:
    struct DryerCycle {
        ChamberCycle watched; ///< what the frames showed
        int asked_min = 0;    ///< the length this app asked for, 0 for a cycle it did not start
        uint64_t started = 0; ///< the start's place in dryer_commands_
    };

    AmsError run_job(const JobRequest& want);
    /// For a script whose answer timed out: Klipper may still be running it, so
    /// the operation is not over and nothing may be queued behind it yet. Sends
    /// M400, which Klipper's gcode queue answers only after that script, and
    /// asks again for as long as that times out too. @p on_ended runs once the
    /// script is over, which says nothing of how it went; @p on_error runs when
    /// the printer went away instead. Both on the main thread. Call without
    /// holding mutex_.
    void wait_out_script(helix::SharedCallback<void()> on_ended,
                         helix::SharedCallback<void(const MoonrakerError&)> on_error);

    void finish_job(uint64_t id, JobKind kind, const JobPlan& plan, JobOutcome outcome,
                    const std::string& why);
    /// Puts the lane, its record and its spool back as @p undo has them, withdraws the pending
    /// edit with @p reason and repaints, less what later edits changed. Main thread, without
    /// mutex_.
    void undo_edit(const std::shared_ptr<EditUndo>& undo, const std::string& reason);
    /// Lay the temperatures @p slot_index's record states onto @p slot. The lane
    /// sources carry none (apply_resolved_lane()), so a backend whose firmware
    /// holds none of its own for an edit calls this wherever it paints a slot,
    /// or the next edit saves the firmware's temperatures over the picked
    /// product's. Skipped when the lane shows another material than the record
    /// names. Caller holds mutex_.
    void apply_record_temps_locked(int slot_index, SlotInfo& slot) const;

    [[nodiscard]] bool offers(JobKind kind) const;
    void publish_job_locked();
    /// Words the stuck action's error in the current language.
    void say_stuck_locked();
    /// The firmware or Klipper failed a job with JobPlan::heats_nozzle that only just ended.
    void nozzle_off_after_failure_locked();
    /// Ends the ERROR of a refusal the console already explained, once the screen has seen it.
    void settle_console_refusal();

    /// Without @p start it is a stop.
    AmsError send_dryer(int unit, const std::optional<DryingRequest>& start, uint64_t place,
                        const std::string& gcode);
    void settle_dryer(int unit, const std::optional<DryingRequest>& start, uint64_t place,
                      std::optional<JobOutcome> outcome);

    EditUndoLog edit_undos_; ///< Guarded by mutex_
    /// The last failure is a refusal with RefusalReport::Console. Guarded by mutex_.
    bool refusal_on_console_ = false;
    std::string stuck_doing_; ///< the status line the stuck action had
    /// When the last job that leaves the nozzle hot ended, until its failure is dealt with.
    std::optional<helix::AmsJob::Clock::time_point> heated_until_;
    std::unordered_map<std::string, std::any> sent_values_; ///< by device action id
    std::unordered_map<int, bool> bay_present_;             ///< what each bay last read as
    std::unordered_map<int, DryerCycle> dryer_cycles_;      ///< by unit
    /// Counts the dryer commands sent, so the answer to a stop never ends a cycle started
    /// after it, in whatever order the two answers arrive.
    uint64_t dryer_commands_ = 0;
};

/// The dryer capability of an engine backend: a member of it, returned from capability().
class EngineDryer final : public IDryer {
  public:
    explicit EngineDryer(AmsEngineBackend& engine) : engine_(engine) {}

    [[nodiscard]] DryerInfo get_dryer_info(int unit = 0) const override {
        return engine_.dryer_info_of(unit);
    }
    AmsError start_drying(float temp_c, int duration_min, int fan_pct = -1, int unit = 0) override {
        return engine_.start_dryer(request(temp_c, duration_min, fan_pct, unit));
    }
    AmsError start_drying_request(const DryingRequest& request) override {
        return engine_.start_dryer(request);
    }
    AmsError update_drying(float temp_c = -1, int duration_min = -1, int fan_pct = -1,
                           int unit = 0) override {
        return engine_.update_dryer(request(temp_c, duration_min, fan_pct, unit));
    }
    AmsError stop_drying(int unit = 0) override {
        return engine_.stop_dryer(unit);
    }
    AmsError stop_drying_gates(int unit, const std::vector<int>& gates) override {
        return gates.empty() ? engine_.stop_dryer(unit) : engine_.stop_dryer_gates(unit, gates);
    }

  private:
    [[nodiscard]] static DryingRequest request(float temp_c, int duration_min, int fan_pct,
                                               int unit) {
        DryingRequest request;
        request.temp_c = temp_c;
        request.duration_min = duration_min;
        request.fan_pct = fan_pct;
        request.unit = unit;
        return request;
    }

    AmsEngineBackend& engine_;
};

} // namespace helix
