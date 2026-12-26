// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_engine_backend.h
 * @brief The engine every filament backend runs on
 *
 * A backend answers questions about its firmware; the engine acts. Each `*_locked` hook runs
 * with mutex_ held, reads members, and returns plain data. A hook never locks, sends, emits an
 * event, or repeats a check the engine makes: started, busy, printing, slot range, value
 * range, dryer limits.
 *
 * Every public call and every hook runs on the main thread, answers included. mutex_ is for
 * the readers on other threads. The engine releases it before anything is sent or emitted.
 *
 * What the engine decides for all backends:
 *  - state changes when Klipper has run a command, never when it was sent;
 *  - a timeout is not an end: the job goes on until Klipper is through the script;
 *  - a job Klipper rejects ends in AmsAction::ERROR with Klipper's words;
 *  - an edit shows and is recorded at once, and goes back whole when Klipper rejects it.
 */

#pragma once

#include "ams_action_table.h"
#include "ams_dryer.h"
#include "ams_job.h"
#include "ams_lane_plan.h"
#include "ams_subscription_backend.h"
#include "filament_slot_override_store.h"
#include "lane_binding.h"

#include <any>
#include <cstdint>
#include <ctime>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace helix {

/// What an error answer says about the script it answers. nullopt: Klipper may still be
/// running it, so nothing has ended (a timeout).
[[nodiscard]] std::optional<JobOutcome> job_outcome_of(const MoonrakerError& err);

class AmsEngineBackend : public AmsSubscriptionBackend {
  public:
    using AmsSubscriptionBackend::AmsSubscriptionBackend;

    // Operations. Each asks plan_job_locked() and runs the plan.
    AmsError eject_lane(int slot_index) override;
    AmsError enable_bypass() final;
    AmsError disable_bypass() final;
    /// Reaches the printer while an operation is stuck, so it does not ask for idle. A backend
    /// whose recovery would resume a paused print refuses it in its plan while job_ runs.
    AmsError recover() final;
    AmsError reset() final;
    [[nodiscard]] bool recover_available() const final;
    [[nodiscard]] bool reset_available() const final;
    /// False while a script of ours runs: Klipper would read the cancel only after it.
    [[nodiscard]] bool can_cancel_operation() const override;
    AmsError clear_fault(int slot_index) override;
    void on_klipper_restarted() override;

    // Lanes
    AmsError apply_user_edit(int slot_index, const SlotInfo& edited) final;

    // Device actions
    [[nodiscard]] std::vector<helix::printer::DeviceAction> get_device_actions() const override;

    // Dryer, reached through EngineDryer
    [[nodiscard]] DryerInfo dryer_info_of(int unit) const;
    /// Starts @p request; a temp_c of 0 stops it, on the named gates or on the whole unit.
    AmsError send_dryer(const DryingRequest& request);

  protected:
    // What a backend writes

    /// Turn @p want into @p plan, or say why not. The answer for a kind the firmware has no
    /// command for is not_offered(want). Changes nothing: the engine also asks this to learn
    /// whether a control is offered.
    [[nodiscard]] virtual AmsError plan_job_locked(const JobRequest& want, JobPlan& plan) const = 0;

    /// How @p edited, made on a slot that reads @p before, is stored.
    [[nodiscard]] virtual helix::ams::EditPlan
    plan_edit_locked(int slot_index, const SlotInfo& before, const SlotInfo& edited) const = 0;

    /// The firmware took the edit, or the record was all there was to write. For state of the
    /// backend's own that follows the edit.
    virtual void on_edit_written_locked(int slot_index, const helix::ams::EditPlan& plan) {
        (void)slot_index;
        (void)plan;
    }

    /// The job is about to be sent. For what has to be remembered from before it moves.
    virtual void on_job_started_locked(const JobRequest& want, const JobPlan& plan) {
        (void)want;
        (void)plan;
    }
    /// The job's script is over. After Ran, a backend with a sensor to ask says whether the
    /// filament really moved. After Refused the job has failed whatever this returns, and a
    /// failed() verdict only words it better than Klipper did.
    [[nodiscard]] virtual JobVerdict on_job_ended_locked(const JobRequest& want,
                                                         const JobPlan& plan, JobOutcome outcome) {
        (void)want;
        (void)plan;
        (void)outcome;
        return {};
    }

    /// What a reader physically found on the spool @p fingerprint names. The default finds
    /// nothing, which makes every insert ask.
    [[nodiscard]] virtual helix::ams::SpoolEvidence
    evidence_of_locked(int slot_index, const std::string& fingerprint) const {
        (void)slot_index;
        (void)fingerprint;
        return {};
    }

    [[nodiscard]] virtual helix::printer::DeviceActionTable action_table() const {
        return {};
    }
    [[nodiscard]] virtual std::vector<helix::printer::ActionTarget>
    action_targets_locked(uint8_t kind) const {
        (void)kind;
        return {};
    }
    [[nodiscard]] virtual helix::printer::ActionState
    action_state_locked(const helix::printer::DeviceActionSpec& spec,
                        const helix::printer::ActionTarget& target) const {
        (void)spec;
        (void)target;
        return {};
    }
    /// Carries out a row with no command of its own. Runs without mutex_.
    virtual AmsError run_action(const helix::printer::DeviceActionSpec& spec,
                                const helix::printer::ActionTarget& target, const std::any& value);

    /// The dryer in @p unit as the firmware reports it, null when there is none.
    [[nodiscard]] virtual const DryerInfo* dryer_locked(int unit) const {
        (void)unit;
        return nullptr;
    }
    /// The commands for @p request, already inside the dryer's limits; temp_c 0 is a stop.
    [[nodiscard]] virtual AmsError dryer_gcode_locked(const DryingRequest& request,
                                                      std::string& gcode) const;

    // What a backend calls

    [[nodiscard]] static AmsError not_offered(const JobRequest& want);

    /// Files @p reading with the lane's other sources and paints @p slot from all of them.
    void converge_lane_locked(int slot_index, SlotInfo& slot,
                              const helix::ams::LaneReading& reading);

    /// The firmware's action this frame, which system_info_.action then follows. @p token as
    /// in AmsJob::report().
    void report_action_locked(AmsAction action, const std::string& token = {});

    /// How long the firmware may report @p action before it reads as stuck.
    [[nodiscard]] virtual std::chrono::seconds action_budget(AmsAction action) const {
        (void)action;
        return kDefaultActionBudget;
    }

    /// Sends @p gcode and runs @p ran once Klipper has run it, under mutex_. A timeout counts
    /// as run: the command waits behind a longer script and follows it. @p refused runs without
    /// mutex_.
    AmsError send_then(const std::string& gcode, helix::SharedCallback<void()> ran_locked,
                       helix::SharedCallback<void(const MoonrakerError&)> refused = nullptr);

    /// Sends EditPlan::script. G-code by default; a backend whose edits go to a Moonraker
    /// component sends them there and answers through the same two callbacks.
    virtual AmsError send_edit(int slot_index, const helix::ams::EditPlan& plan,
                               helix::SharedCallback<void()> written,
                               helix::SharedCallback<void(const MoonrakerError&)> refused);

    /// Plans @p want and sends it. For a backend that starts a job of its own accord; the
    /// public operations end here too.
    AmsError run_job(const JobRequest& want);

    AmsJob job_; ///< Guarded by mutex_

    AmsError do_load_filament(int slot_index) override;
    AmsError do_load_filament_measured(int slot_index) override;
    AmsError do_unload_filament(int slot_index) override;
    AmsError do_select_slot(int slot_index) override;
    AmsError do_change_tool(int tool_number) override;
    AmsError do_park_active_tool() override;
    AmsError do_filament_batch(const std::vector<int>& slots, bool load) override;
    AmsError do_cancel() override;
    AmsError do_execute_device_action(const std::string& action_id, const std::any& value) override;

  private:
    /// A cycle this app started, until Klipper has taken its stop.
    struct DryerRun {
        std::time_t end_epoch = 0;
        DryingRequest request;
        unsigned starts = 0; ///< an answer to an older command leaves a newer cycle alone
    };

    struct SentValue {
        std::any value;
        std::any firmware_before; ///< another firmware value than this one replaces ours
    };

    [[nodiscard]] bool offers(JobKind kind) const;
    void finish_job(uint64_t id, const JobRequest& want, const JobPlan& plan, JobOutcome outcome,
                    const std::string& klipper_said);
    void publish_job_locked();
    helix::ams::InsertVerdict judge_fingerprint_locked(int slot_index, SlotInfo& slot,
                                                       const std::string& observed);

    helix::ams::SlotFingerprintTracker spool_tracker_;
    std::unordered_map<int, DryerRun> dryer_runs_;           ///< by unit
    std::unordered_map<std::string, SentValue> sent_values_; ///< by device action id
};

/**
 * @brief The dryer capability, for a backend whose units have one
 *
 * A member of the backend, which returns it from capability(). A dryer that can do more than
 * hold a temperature for a time derives from this.
 */
class EngineDryer : public IDryer {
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
        return engine_.send_dryer(request);
    }
    AmsError start_drying_request(const DryingRequest& request) override {
        return engine_.send_dryer(request);
    }
    AmsError stop_drying(int unit = 0) override {
        return stop_drying_gates(unit, {});
    }
    AmsError stop_drying_gates(int unit, const std::vector<int>& gates) override {
        DryingRequest stop;
        stop.unit = unit;
        stop.gates = gates;
        return engine_.send_dryer(stop);
    }
    AmsError update_drying(float temp_c = -1, int duration_min = -1, int fan_pct = -1,
                           int unit = 0) override;

  private:
    AmsEngineBackend& engine_;
};

} // namespace helix
