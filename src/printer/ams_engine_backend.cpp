// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_engine_backend.h"

#include "dryer_request.h"
#include "lane_apply.h"
#include "moonraker_error.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <utility>

namespace helix {

std::optional<JobOutcome> job_outcome_of(const MoonrakerError& err) {
    if (err.command_may_still_run()) {
        return std::nullopt;
    }
    if (err.raised_by_klipper()) {
        return JobOutcome::Refused;
    }
    return err.is_transport_loss() || err.is_klippy_disconnect() ? JobOutcome::Lost
                                                                 : JobOutcome::NotSent;
}

// AmsJob

uint64_t AmsJob::begin(const JobPlan& plan) {
    if (plan.action == AmsAction::IDLE) {
        return 0;
    }
    pending_ = plan.action;
    target_slot_ = plan.target_slot;
    stopped_ = false;
    failure_.clear();
    return ++id_;
}

bool AmsJob::end(uint64_t id, JobOutcome outcome, const std::string& why) {
    if (id != 0) {
        if (id != id_ || !running()) {
            return false;
        }
        pending_ = AmsAction::IDLE;
        target_slot_ = -1;
        stopped_ = outcome == JobOutcome::Lost || outcome == JobOutcome::NotSent;
        failure_.clear();
    }
    if (outcome == JobOutcome::Refused || outcome == JobOutcome::NotSent) {
        failure_ = why;
    }
    return true;
}

void AmsJob::report(AmsAction action) {
    if (ams_action_is_busy(action) && !ams_action_is_busy(reported_)) {
        stopped_ = false;
    }
    reported_ = action;
}

void AmsJob::forget() {
    if (running() || ams_action_is_busy(reported_)) {
        stopped_ = true;
    }
    pending_ = AmsAction::IDLE;
    target_slot_ = -1;
    if (ams_action_is_busy(reported_)) {
        reported_ = AmsAction::IDLE;
    }
}

AmsAction AmsJob::shown() const {
    if (running()) {
        return pending_;
    }
    return !failure_.empty() && !ams_action_is_busy(reported_) ? AmsAction::ERROR : reported_;
}

// Jobs

AmsError AmsEngineBackend::not_offered(const JobRequest& want) {
    static constexpr const char* kNames[] = {"Load",   "Unload",  "Slot selection", "Tool change",
                                             "Cancel", "Recover", "Reset"};
    return AmsErrorHelper::not_supported(kNames[static_cast<std::size_t>(want.kind)]);
}

AmsError AmsEngineBackend::started_locked() const {
    return running_ ? AmsErrorHelper::success()
                    : AmsErrorHelper::not_connected(std::string(backend_log_tag()) +
                                                    " backend not started");
}

void AmsEngineBackend::publish_job_locked() {
    system_info_.action = job_.shown();
    system_info_.pending_target_slot = job_.target_slot();
    system_info_.operation_stopped = job_.stopped();
    if (system_info_.action == AmsAction::ERROR && !job_.failure().empty()) {
        system_info_.operation_detail = job_.failure();
    }
}

void AmsEngineBackend::report_action_locked(AmsAction action) {
    job_.report(action);
    publish_job_locked();
}

void AmsEngineBackend::clear_failure_locked() {
    job_.clear_failure();
    system_info_.operation_detail.clear();
    publish_job_locked();
}

AmsError AmsEngineBackend::run_job(const JobRequest& want) {
    JobPlan plan;
    uint64_t id = 0;
    {
        // The plan and the busy state it leads to share one critical section, so nothing
        // changes between the decision and the claim.
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = started_locked(); !refused.success()) {
            return refused;
        }
        if (AmsError refused = plan_job_locked(want, plan); !refused.success()) {
            return refused;
        }
        if (want.kind == JobKind::Cancel && job_.running()) {
            return AmsErrorHelper::busy("an operation this screen started");
        }
        id = job_.begin(plan);
        if (id != 0) {
            system_info_.operation_detail.clear();
            publish_job_locked();
        }
    }
    if (id != 0) {
        emit_event(EVENT_STATE_CHANGED);
    }

    const auto ended = [this, id, kind = want.kind,
                        done_event = plan.done_event](JobOutcome outcome, const std::string& why) {
        finish_job(id, kind, done_event, outcome, why);
    };
    auto token = lifetime_.token();
    AmsError sent = execute_gcode(
        plan.gcode, [ended] { ended(JobOutcome::Ran, {}); },
        [this, id, token, ended](const MoonrakerError& err) {
            // Without a connection this runs inside execute_gcode(), whose return value
            // below then ends the job first.
            token.defer("AmsEngineBackend::job_failed", [this, id, ended, err] {
                const auto outcome = job_outcome_of(err);
                if (outcome || id == 0) { // nobody waits for an unseen job
                    ended(outcome.value_or(JobOutcome::Unanswered), err.localized_message());
                    return;
                }
                wait_out_script([ended] { ended(JobOutcome::Unanswered, {}); },
                                [ended](const MoonrakerError& gone) {
                                    ended(job_outcome_of(gone).value_or(JobOutcome::Lost),
                                          gone.localized_message());
                                });
            });
        },
        /*silent=*/id == 0);
    if (!sent.success()) {
        ended(JobOutcome::NotSent, {}); // the caller reports @p sent
    }
    return sent;
}

void AmsEngineBackend::finish_job(uint64_t id, JobKind kind, const char* done_event,
                                  JobOutcome outcome, const std::string& why) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!job_.end(id, outcome, why)) {
            spdlog::debug("{} Late answer to an operation already over", backend_log_tag());
            return;
        }
        const bool cleared = kind == JobKind::Recover || kind == JobKind::Reset;
        if (cleared && outcome == JobOutcome::Ran && !job_.failure().empty()) {
            clear_failure_locked();
        } else {
            publish_job_locked();
        }
    }
    if (!why.empty()) {
        spdlog::warn("{} Operation failed: {}", backend_log_tag(), why);
    }
    emit_event(EVENT_STATE_CHANGED);
    if (outcome == JobOutcome::Ran && done_event) {
        emit_event(done_event);
    }
}

AmsError AmsEngineBackend::do_load_filament(int slot_index) {
    return run_job({JobKind::Load, slot_index});
}

AmsError AmsEngineBackend::do_unload_filament(int slot_index) {
    return run_job({JobKind::Unload, slot_index});
}

AmsError AmsEngineBackend::do_select_slot(int slot_index) {
    return run_job({JobKind::Select, slot_index});
}

AmsError AmsEngineBackend::do_change_tool(int tool_number) {
    return run_job({JobKind::ChangeTool, tool_number});
}

AmsError AmsEngineBackend::do_cancel() {
    return run_job({JobKind::Cancel});
}

AmsError AmsEngineBackend::recover() {
    return run_job({JobKind::Recover});
}

AmsError AmsEngineBackend::reset() {
    return run_job({JobKind::Reset});
}

bool AmsEngineBackend::offers(JobKind kind) const {
    std::lock_guard<std::mutex> lock(mutex_);
    JobPlan plan;
    return !(kind == JobKind::Cancel && job_.running()) && plan_job_locked({kind}, plan).success();
}

bool AmsEngineBackend::recover_available() const {
    return offers(JobKind::Recover);
}

bool AmsEngineBackend::reset_available() const {
    return offers(JobKind::Reset);
}

bool AmsEngineBackend::can_cancel_operation() const {
    return offers(JobKind::Cancel);
}

AmsError AmsEngineBackend::clear_fault(int /*slot_index*/) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clear_failure_locked();
    }
    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

void AmsEngineBackend::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        job_.forget();
        system_info_.pending_target_slot = -1;
        system_info_.operation_stopped = job_.stopped();
    }
    // Ends the action itself, and announces it, when it was busy.
    AmsSubscriptionBackend::on_klipper_restarted();
}

// Lanes

void AmsEngineBackend::paint_lane_locked(int slot_index, SlotInfo& slot) {
    prepare_lane_repaint_locked(slot_index, slot);
    apply_resolved_lane(slot, slot_index);
    apply_record_temps_locked(slot_index, slot);
}

void AmsEngineBackend::repaint_slot_from_lane(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (SlotInfo* slot = cached_slot_locked(slot_index)) {
        paint_lane_locked(slot_index, *slot);
    }
}

AmsError AmsEngineBackend::apply_user_edit(int slot_index, const SlotInfo& edited) {
    helix::ams::EditPlan plan;
    std::shared_ptr<EditUndo> undo;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        SlotInfo* slot = cached_slot_locked(slot_index);
        if (!slot) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                slot_index_bound_locked() - 1);
        }
        plan = plan_edit_locked(slot_index, *slot, edited);
        if (plan.refusal) {
            return *plan.refusal;
        }
        // Every edit begins one, sent or not, so an older edit refused later finds it is
        // not the latest and leaves the lane alone.
        undo = begin_edit_undo_locked(slot_index, *slot);
        undo->recorded = plan.record;
        slot->assign_filament_fields(edited);
        if (plan.record) {
            persist_user_record_locked(slot_index, edited);
        }
    }
    if (!plan.command.empty()) {
        AmsError sent = send_edit(slot_index, plan.command, undo_edit_if_rejected(undo));
        if (!sent.success()) {
            undo_edit(undo, sent.user_msg);
            return sent;
        }
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return AmsErrorHelper::success();
}

// Dryer

DryerInfo AmsEngineBackend::dryer_info_of(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const DryerInfo* dryer = dryer_locked(unit);
    if (!dryer) {
        return DryerInfo{.supported = false};
    }
    DryerInfo info = *dryer;
    const auto cycle = dryer_cycles_.find(unit);
    if (info.active && cycle != dryer_cycles_.end()) {
        info.duration_min = std::max({0, cycle->second.asked_min, cycle->second.watched.total_min});
    }
    return info;
}

void AmsEngineBackend::watch_dryer_locked(int unit, const DryerInfo& reading) {
    DryerCycle& cycle = dryer_cycles_[unit];
    cycle.watched = next_chamber_cycle(cycle.watched, true, reading.active, reading.remaining_min);
    if (!reading.active) {
        cycle.asked_min = 0;
    }
}

AmsError AmsEngineBackend::start_dryer(const DryingRequest& request) {
    std::string gcode;
    uint64_t place = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = started_locked(); !refused.success()) {
            return refused;
        }
        const DryerInfo* dryer = dryer_locked(request.unit);
        if (!dryer) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        const DryerLimits limits = DryerLimits::of(*dryer);
        if (!(limits.max_temp_c > 0.0f)) {
            spdlog::warn("{} Unit {} states no dryer ceiling ({}); judging against {}°C",
                         backend_log_tag(), request.unit, limits.max_temp_c, limits.ceiling_c());
        }
        const auto verdict = classify_dryer_request(limits, request.temp_c, request.duration_min);
        if (!verdict.accepted()) {
            return dryer_refusal_error(verdict, limits);
        }
        if (AmsError refused = dryer_start_gcode_locked(request, gcode); !refused.success()) {
            return refused;
        }
        place = ++dryer_commands_;
    }
    return send_dryer(request.unit, request.duration_min, place, gcode);
}

AmsError AmsEngineBackend::stop_dryer(int unit) {
    std::string gcode;
    uint64_t place = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = started_locked(); !refused.success()) {
            return refused;
        }
        if (!dryer_locked(unit)) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        if (AmsError refused = dryer_stop_gcode_locked(unit, gcode); !refused.success()) {
            return refused;
        }
        place = ++dryer_commands_;
    }
    return send_dryer(unit, 0, place, gcode);
}

AmsError AmsEngineBackend::send_dryer(int unit, int asked_min, uint64_t place,
                                      const std::string& gcode) {
    return execute_gcode(
        gcode,
        [this, unit, asked_min, place] { settle_dryer(unit, asked_min, place, JobOutcome::Ran); },
        [this, unit, asked_min, place](const MoonrakerError& err) {
            settle_dryer(unit, asked_min, place, job_outcome_of(err));
        },
        /*silent=*/true);
}

void AmsEngineBackend::settle_dryer(int unit, int asked_min, uint64_t place,
                                    std::optional<JobOutcome> outcome) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto cycle = dryer_cycles_.find(unit);
        if (cycle != dryer_cycles_.end() && cycle->second.started > place) {
            return; // a newer start has been answered already
        }
        // In doubt the heat is on: only a refused start and a stop that ran count as off.
        if (asked_min > 0) {
            if (outcome == JobOutcome::Refused || outcome == JobOutcome::NotSent) {
                return;
            }
            dryer_cycles_[unit] = {{}, asked_min, place};
        } else {
            if (outcome != JobOutcome::Ran) {
                return;
            }
            dryer_cycles_.erase(unit);
        }
    }
    emit_event(EVENT_STATE_CHANGED);
}

} // namespace helix
