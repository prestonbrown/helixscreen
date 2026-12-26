// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_engine_backend.h
 * @brief The engine under a filament backend
 *
 * A backend answers questions about its firmware; the engine acts. Each `*_locked` hook runs
 * with mutex_ held, reads members, and returns plain data. A hook never locks, sends, emits an
 * event, or repeats a check the engine makes: started, busy, dryer limits.
 *
 * Every call that acts, every hook and every answer runs on the main thread. mutex_ is for
 * the readers on other threads. The engine releases it before anything is sent or emitted.
 *
 * What the engine decides for its backends:
 *  - state changes when Klipper has run a command, never when it was sent;
 *  - a timeout is not an end: the job goes on until Klipper is through the script;
 *  - a job Klipper rejects ends in AmsAction::ERROR with Klipper's words;
 *  - an edit shows and is recorded at once, and goes back whole when the printer rejects it;
 *  - temperatures only our record holds are laid over every repaint of the lane;
 *  - a dryer cycle is over only once its own stop has run.
 *
 * Design and the parts still to come: docs/devel/plans/2026-12-26-filament-engine.md.
 */

#pragma once

#include "ams_dryer.h"
#include "ams_job.h"
#include "ams_lane_plan.h"
#include "ams_subscription_backend.h"
#include "dryer_summary.h"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>

namespace helix {

/// What an error answer says about the script it answers. nullopt: Klipper may still be
/// running it, so nothing has ended (a timeout).
[[nodiscard]] std::optional<JobOutcome> job_outcome_of(const MoonrakerError& err);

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
    [[nodiscard]] bool can_cancel_operation() const final;
    /// Drops the failure a job left on show. Sends nothing.
    AmsError clear_fault(int slot_index) override;
    void on_klipper_restarted() override;
    AmsError enable_bypass() final;
    AmsError disable_bypass() final;

    [[nodiscard]] AmsSystemInfo get_system_info() const final;

    AmsError apply_user_edit(int slot_index, const SlotInfo& edited) final;
    void repaint_slot_from_lane(int slot_index) override;

    // Dryer, reached through EngineDryer
    [[nodiscard]] DryerInfo dryer_info_of(int unit) const;
    AmsError start_dryer(const DryingRequest& request);
    AmsError stop_dryer(int unit);

  protected:
    // What a backend writes

    /// Turn @p want into @p plan, or say why not. The answer for a kind the firmware has no
    /// command for is not_offered(want). Changes nothing: the engine also asks this to learn
    /// whether a control is offered.
    [[nodiscard]] virtual AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const = 0;

    /// A job is over, and nothing has shown that yet: the place for state only the end of the
    /// script settles.
    virtual void on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) {
        (void)kind;
        (void)plan;
        (void)outcome;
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

    /// The dryer in @p unit as the firmware reports it, null when there is none.
    [[nodiscard]] virtual const DryerInfo* dryer_locked(int unit) const = 0;
    /// The command for @p request, already inside the dryer's limits.
    [[nodiscard]] virtual AmsError dryer_start_gcode_locked(const DryingRequest& request,
                                                            std::string& gcode) const = 0;
    [[nodiscard]] virtual AmsError dryer_stop_gcode_locked(int unit, std::string& gcode) const = 0;

    // What a backend calls

    [[nodiscard]] static AmsError not_offered(const JobRequest& want);

    /// The firmware's action this frame, and the slot it is working toward. Call it last in a
    /// frame that rebuilt system_info_: it writes the action, the target slot and a standing
    /// failure's text there.
    void report_action_locked(AmsAction action, int target_slot = -1);
    /// Takes a job's failure off the status line and off the action.
    void clear_failure_locked();

    /// Lay the lane's sources and the record's temperatures over what a frame just stated.
    void overlay_lane_locked(int slot_index, SlotInfo& slot);
    /// The same on a slot no frame has just rewritten: what earlier paints left goes first.
    void paint_lane_locked(int slot_index, SlotInfo& slot);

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

    AmsJob job_; ///< Guarded by mutex_

    AmsError do_load_filament(int slot_index) final;
    AmsError do_unload_filament(int slot_index) final;
    AmsError do_select_slot(int slot_index) final;
    AmsError do_change_tool(int tool_number) final;
    AmsError do_cancel() final;

    void on_stopped() override;
    [[nodiscard]] SlotInfo* cached_slot_locked(int slot_index) final {
        return system_info_.get_slot_global(slot_index);
    }

  private:
    struct DryerCycle {
        ChamberCycle watched; ///< what the frames showed
        int asked_min = 0;    ///< the length this app asked for, 0 for a cycle it did not start
        uint64_t started = 0; ///< the start's place in dryer_commands_
    };

    AmsError run_job(const JobRequest& want);
    void finish_job(uint64_t id, JobKind kind, const JobPlan& plan, JobOutcome outcome,
                    const std::string& why);
    [[nodiscard]] bool offers(JobKind kind) const;
    void publish_job_locked();
    [[nodiscard]] AmsError started_locked() const;

    /// @p asked_min 0 is a stop.
    AmsError send_dryer(int unit, int asked_min, uint64_t place, const std::string& gcode);
    void settle_dryer(int unit, int asked_min, uint64_t place, std::optional<JobOutcome> outcome);

    std::unordered_map<int, bool> bay_present_;        ///< what each bay last read as
    std::unordered_map<int, DryerCycle> dryer_cycles_; ///< by unit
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
        DryingRequest request;
        request.temp_c = temp_c;
        request.duration_min = duration_min;
        request.fan_pct = fan_pct;
        request.unit = unit;
        return engine_.start_dryer(request);
    }
    AmsError stop_drying(int unit = 0) override {
        return engine_.stop_dryer(unit);
    }

  private:
    AmsEngineBackend& engine_;
};

} // namespace helix
