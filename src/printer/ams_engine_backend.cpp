// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_engine_backend.h"

#include "ams_device_action_value.h"
#include "core/text_io.h"
#include "dryer_request.h"
#include "filament_op_dispatch.h" // kExternalSpoolSlot
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "notice.h"
#include "post_op_cooldown_manager.h"
#include "slot_registry.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <tuple>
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
    firmware_phases_ = plan.firmware_phases;
    firmware_ends_ = plan.firmware_ends;
    stopped_ = false;
    let_go_ = false;
    clear_failure();
    return ++id_;
}

bool AmsJob::end(uint64_t id, JobOutcome outcome, const std::string& why) {
    if (id != 0) {
        if (id != id_ || pending_ == AmsAction::IDLE) {
            return false;
        }
        pending_ = AmsAction::IDLE;
        target_slot_ = -1;
        stopped_ = outcome == JobOutcome::Lost || outcome == JobOutcome::NotSent;
        failure_.clear();
        if (firmware_phases_ && !firmware_ends_ && ams_action_is_busy(reported_)) {
            report(AmsAction::IDLE);
        }
    }
    if (outcome == JobOutcome::Refused || outcome == JobOutcome::NotSent) {
        failure_ = why;
    }
    return true;
}

void AmsJob::settle(const JobVerdict& verdict) {
    if (verdict.kind == JobVerdict::Kind::Done) {
        return;
    }
    stopped_ = verdict.kind == JobVerdict::Kind::Stopped;
    failure_ = verdict.why;
}

void AmsJob::report(AmsAction action, int target_slot, const std::string& word) {
    if (ams_action_is_busy(action) && !ams_action_is_busy(reported_)) {
        stopped_ = false;
        clear_failure();
    }
    if (stuck_ && (action != reported_ || word != word_)) {
        clear_failure();
    }
    if (action != reported_) {
        since_ = Clock::now();
    }
    reported_ = action;
    reported_slot_ = target_slot;
    word_ = word;
}

bool AmsJob::overdue(std::chrono::seconds budget) const {
    const bool ends = reported_ != AmsAction::IDLE && reported_ != AmsAction::ERROR &&
                      reported_ != AmsAction::PAUSED;
    return ends && !stuck_ && !running() && Clock::now() - since_ >= budget;
}

void AmsJob::give_up(const std::string& why) {
    stuck_ = true;
    failure_ = why;
}

void AmsJob::clear_failure() {
    if (std::exchange(stuck_, false)) {
        since_ = Clock::now(); // still stuck, it takes a whole budget to say so again
    }
    failure_.clear();
}

void AmsJob::forget() {
    if (running() || ams_action_is_busy(reported_)) {
        stopped_ = true;
    }
    pending_ = AmsAction::IDLE;
    target_slot_ = -1;
    reported_slot_ = -1;
    if (stuck_ || ams_action_is_busy(reported_)) {
        reported_ = AmsAction::IDLE;
    }
    clear_failure();
}

void AmsJob::let_go() {
    let_go_ = true;
    if (firmware_phases_ && ams_action_is_busy(reported_)) {
        report(AmsAction::IDLE);
    }
}

AmsAction AmsJob::shown() const {
    if (running()) {
        const bool firmware_shows =
            ams_action_is_busy(reported_) || (firmware_ends_ && reported_ == AmsAction::ERROR);
        return firmware_phases_ && firmware_shows ? reported_ : pending_;
    }
    return stuck_ || (!failure_.empty() && !ams_action_is_busy(reported_)) ? AmsAction::ERROR
                                                                           : reported_;
}

// Jobs

AmsError AmsEngineBackend::not_offered(const JobRequest& want) {
    static constexpr const char* kNames[] = {"Load",
                                             "Measured load",
                                             "Batch filament ops",
                                             "Unload",
                                             "Batch filament ops",
                                             "Eject",
                                             "Slot selection",
                                             "Tool change",
                                             "Tool park",
                                             "Cancel",
                                             "Recover",
                                             "Reset",
                                             "Bypass",
                                             "Bypass"};
    return AmsErrorHelper::not_supported(kNames[static_cast<std::size_t>(want.kind)]);
}

void AmsEngineBackend::publish_job_locked() {
    system_info_.action = job_.shown();
    system_info_.pending_target_slot = job_.target_slot();
    system_info_.operation_stopped = job_.stopped();
    if (system_info_.action == AmsAction::ERROR && !job_.failure().empty()) {
        system_info_.operation_detail = job_.failure();
    }
}

void AmsEngineBackend::report_action_locked(AmsAction action, int target_slot,
                                            const std::string& word) {
    const std::string failure = job_.failure();
    job_.report(action, target_slot, word);
    if (!failure.empty() && job_.failure().empty() && system_info_.operation_detail == failure) {
        system_info_.operation_detail.clear();
    }
    publish_job_locked();
    expire_action_locked();
}

void AmsEngineBackend::expire_action_locked() {
    if (!job_.overdue(action_budget(job_.reported()))) {
        return;
    }
    spdlog::warn("{} {} never ended; showing an error", backend_log_tag(),
                 ams_action_to_string(job_.reported()));
    stuck_doing_ = system_info_.operation_detail;
    say_stuck_locked();
}

void AmsEngineBackend::say_stuck_locked() {
    job_.give_up(stuck_doing_.empty()
                     ? std::string(TR_NOOP("Filament operation timed out"))
                     : std::string(lv_tr(stuck_doing_.c_str())) + lv_tr(" (timed out)"));
    publish_job_locked();
}

void AmsEngineBackend::refresh_translated_texts() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (job_.stuck()) {
        say_stuck_locked();
    }
}

void AmsEngineBackend::clear_failure_locked() {
    job_.clear_failure();
    system_info_.operation_detail.clear();
    publish_job_locked();
}

AmsError AmsEngineBackend::run_job(const JobRequest& want) {
    const auto plan = std::make_shared<JobPlan>();
    uint64_t id = 0;
    {
        // The plan and the busy state it leads to share one critical section, so nothing
        // changes between the decision and the claim.
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = ready_for_locked(Need::Started); !refused.success()) {
            return refused;
        }
        // An unload may also name a sentinel, which is below every slot.
        const bool external =
            want.target == helix::ui::kExternalSpoolSlot && loads_external_spool_locked();
        const bool names_slot = (want.kind == JobKind::Load && !external) ||
                                want.kind == JobKind::LoadMeasured ||
                                want.kind == JobKind::Select || want.kind == JobKind::Eject ||
                                (want.kind == JobKind::Unload && want.target >= 0);
        if (AmsError bad = validate_slot_index_locked(want.target); names_slot && !bad.success()) {
            return bad;
        }
        for (const int slot : want.slots) {
            if (AmsError bad = validate_slot_index_locked(slot); !bad.success()) {
                return bad;
            }
        }
        if (AmsError refused = plan_job_locked(want, *plan); !refused.success()) {
            return refused;
        }
        if (want.kind == JobKind::Cancel && job_.running()) {
            if (!plan->frees_screen) {
                return AmsErrorHelper::busy("an operation this screen started");
            }
            job_.let_go();
        }
        if (plan->action != AmsAction::IDLE && job_.running()) {
            return AmsErrorHelper::busy(ams_action_to_string(job_.shown()));
        }
        if (plan->needs_idle) {
            if (AmsError refused = ready_for_locked(Need::Idle); !refused.success()) {
                return refused;
            }
        }
        id = job_.begin(*plan);
        if (id != 0) {
            refusal_on_console_ = false;
            system_info_.operation_detail.clear();
            on_job_started_locked(want, *plan);
            publish_job_locked();
        } else {
            on_unseen_job_locked(want, *plan);
            if (plan->frees_screen) {
                publish_job_locked();
            }
        }
    }
    if (id != 0 || plan->frees_screen) {
        emit_event(EVENT_STATE_CHANGED);
    }

    const auto ended = [this, id, kind = want.kind, plan = std::shared_ptr<const JobPlan>(plan)](
                           JobOutcome outcome, const std::string& why) {
        finish_job(id, kind, *plan, outcome, why);
    };
    if (plan->gcode.empty()) {
        ended(JobOutcome::Ran, {});
        return AmsErrorHelper::success();
    }
    auto token = lifetime_.token();
    const auto ran = [ended] { ended(JobOutcome::Ran, {}); };
    const auto failed = [this, id, token, ended](const MoonrakerError& err) {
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
    };
    const auto not_sent = [ended](const MoonrakerError& err) {
        ended(JobOutcome::NotSent, err.localized_message());
    };
    // A Cancel while the toolhead homes stops a script that has yet to go out.
    const auto still_wanted = [this, id, ended]() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (job_.wants(id)) {
                return true;
            }
        }
        ended(JobOutcome::NotSent, {});
        return false;
    };
    AmsError sent = send_job(*plan, ran, failed, not_sent, still_wanted);
    if (!sent.success()) {
        ended(JobOutcome::NotSent, {}); // the caller reports @p sent
    }
    return sent;
}

AmsError AmsEngineBackend::send_job(const JobPlan& plan, helix::SharedCallback<void()> ran,
                                    helix::SharedCallback<void(const MoonrakerError&)> failed,
                                    helix::SharedCallback<void(const MoonrakerError&)> not_sent,
                                    helix::SharedCallback<bool()> still_wanted) {
    // A timeout only makes the engine wait on, so no message says the command timed out. A
    // refusal still shows: Klipper's own error line reaches the user.
    constexpr bool kSilent = true;
    const bool job_reports = plan.refusal_report == RefusalReport::Job;
    if (!plan.home_first && !job_reports && plan.operations == 1) {
        return execute_gcode(plan.gcode, std::move(ran), std::move(failed), kSilent);
    }
    return ensure_homed_then(plan.gcode, std::move(ran), std::move(failed),
                             static_cast<uint32_t>(plan.operations) *
                                 IMoonrakerAPI::kAmsOperationTimeoutMs,
                             /*skip_homing=*/!plan.home_first, kSilent,
                             /*caller_surfaces_errors=*/job_reports, std::move(not_sent),
                             /*bypass_busy_gate=*/false, std::move(still_wanted));
}

void AmsEngineBackend::wait_out_script(
    helix::SharedCallback<void()> on_ended,
    helix::SharedCallback<void(const MoonrakerError&)> on_error) {
    spdlog::warn("{} A script outlasted its answer; waiting for Klipper to finish it",
                 backend_log_tag());
    execute_gcode(
        "M400", on_ended,
        [this, on_ended, on_error](const MoonrakerError& err) {
            if (err.command_may_still_run()) {
                wait_out_script(on_ended, on_error);
            } else {
                on_error(err);
            }
        },
        /*silent=*/true);
}

void AmsEngineBackend::finish_job(uint64_t id, JobKind kind, const JobPlan& plan,
                                  JobOutcome outcome, const std::string& why) {
    const bool refused = outcome == JobOutcome::Refused;
    const bool may_have_run = refused || outcome == JobOutcome::Unanswered;
    JobVerdict verdict;
    bool shows_error = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!job_.end(id, outcome, why)) {
            spdlog::debug("{} Late answer to an operation already over", backend_log_tag());
            return;
        }
        verdict = judge_job_locked(plan, outcome);
        job_.settle(verdict);
        on_job_ended_locked(kind, plan, outcome);
        refusal_on_console_ = refused && plan.refusal_report == RefusalReport::Console;
        const bool cleared = kind == JobKind::Recover || kind == JobKind::Reset;
        if (cleared && outcome == JobOutcome::Ran && !job_.failure().empty()) {
            clear_failure_locked();
        } else {
            publish_job_locked();
        }
        shows_error = job_.shown() == AmsAction::ERROR;
    }
    if (const std::string& said = verdict.why.empty() ? why : verdict.why; !said.empty()) {
        spdlog::warn("{} Operation failed: {}", backend_log_tag(), said);
    }
    if (may_have_run || outcome == JobOutcome::Lost) {
        for (const std::string& line : plan.unwind) {
            execute_gcode(line, nullptr, nullptr, /*silent=*/false);
        }
    }
    // Once an unanswered script is over, nothing says whether it reached its last line.
    if (plan.ends_nozzle_off && may_have_run && !print_holds_printer()) {
        execute_gcode("M104 S0", nullptr, nullptr, /*silent=*/true);
    }
    const bool done = verdict.kind == JobVerdict::Kind::Done;
    // Firmware that answers ok to a failure (AFC, Happy Hare) says so in a frame of its own.
    if (plan.nozzle_done && done && !shows_error &&
        (outcome == JobOutcome::Ran || outcome == JobOutcome::Unanswered)) {
        PostOpCooldownManager::instance().schedule(plan.heater);
    }
    emit_event(EVENT_STATE_CHANGED);
    if (outcome == JobOutcome::Ran && done && plan.done_event) {
        emit_event(plan.done_event);
    }
    if (refused && plan.refusal_report == RefusalReport::Console) {
        lifetime_.token().defer("AmsEngineBackend::console_refusal",
                                [this] { settle_console_refusal(); });
    }
}

void AmsEngineBackend::settle_console_refusal() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!refusal_on_console_ || job_.failure().empty()) {
            return;
        }
        clear_failure_locked();
    }
    emit_event(EVENT_STATE_CHANGED);
}

bool AmsEngineBackend::failure_reported_by_firmware() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return refusal_on_console_;
}

AmsError AmsEngineBackend::do_load_filament(int slot_index) {
    return run_job({JobKind::Load, slot_index});
}

AmsError AmsEngineBackend::do_load_into_head(int slot_index, int head) {
    return run_job({JobKind::Load, slot_index, {}, head});
}

AmsError AmsEngineBackend::do_load_filament_measured(int slot_index) {
    return run_job({JobKind::LoadMeasured, slot_index});
}

AmsError AmsEngineBackend::do_filament_batch(const std::vector<int>& slots, bool load) {
    if (slots.empty()) {
        return AmsErrorHelper::invalid_parameter("batch filament op with no slots");
    }
    return run_job({load ? JobKind::LoadBatch : JobKind::UnloadBatch, -1, slots});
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

AmsError AmsEngineBackend::do_park_active_tool() {
    return run_job({JobKind::Park});
}

AmsError AmsEngineBackend::do_cancel() {
    return run_job({JobKind::Cancel});
}

AmsError AmsEngineBackend::run_eject(int slot_index) {
    return run_job({JobKind::Eject, slot_index});
}

AmsError AmsEngineBackend::recover() {
    return run_job({JobKind::Recover});
}

AmsError AmsEngineBackend::reset() {
    return run_job({JobKind::Reset});
}

AmsError AmsEngineBackend::enable_bypass() {
    return run_job({JobKind::BypassOn});
}

AmsError AmsEngineBackend::disable_bypass() {
    return run_job({JobKind::BypassOff});
}

AmsSystemInfo AmsEngineBackend::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // The UI asks for as long as an operation shows. No frame comes from a silent printer.
    const_cast<AmsEngineBackend*>(this)->expire_action_locked();
    AmsSystemInfo info = system_info_locked();
    info.action = published_action_locked();
    return info;
}

bool AmsEngineBackend::offers(JobKind kind) const {
    std::lock_guard<std::mutex> lock(mutex_);
    JobPlan plan;
    return plan_job_locked({kind}, plan).success() &&
           (kind != JobKind::Cancel || plan.frees_screen || !job_.running());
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
    bool still_failing = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clear_failure_locked();
        still_failing = system_info_.action == AmsAction::ERROR;
    }
    emit_event(EVENT_STATE_CHANGED);
    return still_failing ? AmsErrorHelper::not_supported("Clearing a fault the firmware reports")
                         : AmsErrorHelper::success();
}

void AmsEngineBackend::on_stopped() {
    std::lock_guard<std::mutex> lock(mutex_);
    job_.forget(); // no answer reaches a stopped backend's screen
    publish_job_locked();
}

void AmsEngineBackend::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        sent_values_.clear();
        const bool had_failed = !job_.failure().empty();
        job_.forget();
        if (had_failed) {
            clear_failure_locked();
        }
        system_info_.pending_target_slot = -1;
        system_info_.operation_stopped = job_.stopped();
    }
    // Ends the action itself, and announces it, when it was busy.
    AmsSubscriptionBackend::on_klipper_restarted();
}

// Device actions

AmsError AmsEngineBackend::send_unreported(const std::string& action_id, std::any value,
                                           const std::string& gcode) {
    std::any before;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        before = std::exchange(sent_values_[action_id], value);
    }
    return execute_gcode(
        gcode, [] {},
        [this, action_id, value, before](const MoonrakerError& err) {
            if (err.unanswered()) {
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                const auto shown = sent_values_.find(action_id);
                if (shown == sent_values_.end() ||
                    !helix::printer::device_action_values_equal(shown->second, value)) {
                    return; // changed again since
                }
                shown->second = before;
            }
            emit_event(EVENT_STATE_CHANGED);
        },
        /*silent=*/true);
}

void AmsEngineBackend::show_sent_values_locked(
    std::vector<helix::printer::DeviceAction>& actions) const {
    for (helix::printer::DeviceAction& action : actions) {
        const auto sent = sent_values_.find(action.id);
        if (sent != sent_values_.end() && sent->second.has_value()) {
            action.current_value = sent->second;
        }
    }
}

// Lanes

void AmsEngineBackend::overlay_lane_locked(int slot_index, SlotInfo& slot) {
    apply_resolved_lane(slot, slot_index);
    const int stated_min = slot.nozzle_temp_min;
    const int stated_max = slot.nozzle_temp_max;
    apply_record_temps_locked(slot_index, slot);
    if (firmware_holds_nozzle_temp_locked()) {
        slot.nozzle_temp_min = stated_min;
        slot.nozzle_temp_max = stated_max;
    }
}

void AmsEngineBackend::apply_record_temps_locked(int slot_index, SlotInfo& slot) const {
    const auto it = overrides_.find(slot_index);
    if (it == overrides_.end() || it->second.external_mirror || !lane_records_describe_slots()) {
        return;
    }
    const helix::ams::FilamentSlotOverride& record = it->second;
    const std::string shown =
        helix::ams::resolved_lane(lane_id(slot_index)).material.value_or(slot.material);
    if (!record.material.empty() && !helix::text_io::equals_ignore_case(record.material, shown)) {
        return;
    }
    // A record naming no temperature is saved with its material's defaults
    // (to_lane_data_record()), so one equal to the default states nothing: painted as
    // one number it would narrow the material's range.
    helix::ams::FilamentSlotOverride unstated;
    unstated.material = record.material.empty() ? shown : record.material;
    const helix::ams::ResolvedTemps defaults = helix::ams::resolved_temps(unstated);
    const auto stands = [](int recorded, int by_default) {
        return recorded > 0 && recorded != by_default;
    };
    if (stands(record.nozzle_temp, defaults.nozzle_temp) &&
        record.nozzle_temp != slot.nozzle_print_temp()) {
        slot.nozzle_temp_min = record.nozzle_temp;
        slot.nozzle_temp_max = record.nozzle_temp;
    }
    if (stands(record.bed_temp, defaults.bed_temp)) {
        slot.bed_temp = record.bed_temp;
    }
}

void AmsEngineBackend::paint_lane_locked(int slot_index, SlotInfo& slot) {
    prepare_lane_repaint_locked(slot_index, slot);
    overlay_lane_locked(slot_index, slot);
}

void AmsEngineBackend::show_stated_temps_locked(int slot_index, SlotInfo& slot) const {
    const auto stated = stated_temps_.find(slot_index);
    std::tie(slot.nozzle_temp_min, slot.nozzle_temp_max) =
        stated == stated_temps_.end() ? std::pair(0, 0) : stated->second;
    slot.bed_temp = 0; // no firmware states one
}

std::optional<helix::ams::TagReading> AmsEngineBackend::tag_reading(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto reading = tag_readings_.find(slot_index);
    return reading == tag_readings_.end() ? std::nullopt : std::optional(reading->second);
}

bool AmsEngineBackend::spool_put_in_locked(int bay, std::optional<bool> present) {
    if (!present) {
        return false;
    }
    // The first look at a bay compares it with itself, so it is no insert.
    const auto seen = bay_present_.try_emplace(bay, *present).first;
    const bool was_empty = !std::exchange(seen->second, *present);
    return was_empty && *present;
}

void AmsEngineBackend::offer_same_spool(int slot_index, std::string material,
                                        std::function<void()> confirmed) {
    // The answer may come long after this backend is gone.
    std::function<void()> kept;
    if (confirmed) {
        kept = [token = lifetime_.token(), confirmed = std::move(confirmed)] {
            token.defer("AmsEngineBackend::record_kept", confirmed);
        };
    }
    lifetime_.token().defer("AmsEngineBackend::offer_same_spool",
                            [slot_index, material = std::move(material), kept = std::move(kept)] {
                                publish_ui_request({UiRequestKind::OfferClearAfterUnverifiedInsert,
                                                    slot_index, nullptr, 0, material, kept});
                            });
}

void AmsEngineBackend::repaint_slot_from_lane(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (SlotInfo* slot = cached_slot_locked(slot_index)) {
        paint_lane_locked(slot_index, *slot);
    }
}

std::function<void()>
AmsEngineBackend::map_tool_with_edit_locked(helix::printer::SlotRegistry& slots, int slot_index,
                                            const SlotInfo& before, const SlotInfo& edited) {
    const int tool = edited.mapped_tool;
    const int was = before.mapped_tool;
    if (tool < 0 || tool == was) {
        return {};
    }
    const int displaced = slots.slot_for_tool(tool);
    slots.set_tool_mapping(slot_index, tool);
    return [this, &slots, slot_index, was, displaced, tool] {
        std::lock_guard<std::mutex> lock(mutex_);
        if (was >= 0) {
            slots.set_tool_mapping(slot_index, was);
        }
        if (displaced >= 0 && displaced != slot_index) {
            slots.set_tool_mapping(displaced, tool);
        }
    };
}

AmsError AmsEngineBackend::send_edit(int /*slot_index*/, const std::string& command,
                                     helix::SharedCallback<void()> taken,
                                     helix::SharedCallback<void(const MoonrakerError&)> refused) {
    return execute_gcode(command, std::move(taken), std::move(refused), /*silent=*/false);
}

void AmsEngineBackend::undo_edit(const std::shared_ptr<EditUndo>& undo, const std::string& reason) {
    const int slot_index = undo->slot_index;
    const helix::ams::LaneId lane = lane_id(slot_index);
    std::optional<EditUndoLog::Refused> refused;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        refused = edit_undos_.refuse(undo);
    }
    if (!refused) {
        return;
    }
    const EditedLane& before = refused->before();
    spdlog::warn("{} edit of slot {} undone: {}", backend_log_tag(), slot_index, reason);
    // Ahead of the record's own save, whose answer would settle it as written.
    helix::ams::withdraw_pending(lane, reason);
    forget_edit_awaiting_echo(slot_index);
    std::optional<float> weight_less_used;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        SlotInfo* slot = cached_slot_locked(slot_index);
        SlotInfo shown = slot != nullptr ? *slot : before.shown;
        std::optional<helix::ams::FilamentSlotOverride> record;
        if (const auto it = overrides_.find(slot_index); it != overrides_.end()) {
            record = it->second;
        }
        refused->take_off(shown, record);
        if (!refused->reweighed() && shown.remaining_weight_g != before.shown.remaining_weight_g) {
            weight_less_used = shown.remaining_weight_g;
        }
        if (undo->recorded) {
            put_record_back_locked(slot_index, record);
        }
        if (slot != nullptr) {
            slot->assign_filament_fields(shown);
        }
    }
    if (weight_less_used) {
        helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
        metered.remaining_weight_g = *weight_less_used;
        helix::ams::ingest(lane, metered);
    }
    if (before.spoolman && !helix::ams::lane_sources(lane).spoolman) {
        helix::ams::ingest(lane, *before.spoolman);
    }
    if (undo->also_undo) {
        undo->also_undo();
    }
    repaint_slot_from_lane(slot_index);
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

void AmsEngineBackend::on_spool_replaced_locked(int slot_index) {
    const auto left = overrides_.find(slot_index);
    edit_undos_.spool_replaced(slot_index, kept_on_clear(),
                               left == overrides_.end() ? std::nullopt
                                                        : std::optional(left->second));
}

bool AmsEngineBackend::edit_answer_out_locked(int slot_index) const {
    return edit_undos_.answer_out(slot_index);
}

AmsError AmsEngineBackend::apply_user_edit(int slot_index, const SlotInfo& edited) {
    helix::ams::EditPlan plan;
    std::shared_ptr<EditUndo> undo;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        SlotInfo* slot = validate_slot_index_locked(slot_index).success()
                             ? cached_slot_locked(slot_index)
                             : nullptr;
        if (!slot) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                slot_index_bound_locked() - 1);
        }
        plan = plan_edit_locked(slot_index, *slot, edited);
        if (plan.refusal) {
            return *plan.refusal;
        }
        const SlotInfo& kept = plan.stored ? *plan.stored : edited;
        EditedLane before{*slot, std::nullopt,
                          helix::ams::lane_sources(lane_id(slot_index)).spoolman};
        if (const auto held = overrides_.find(slot_index); held != overrides_.end()) {
            before.record = held->second;
        }
        undo = edit_undos_.begin(slot_index, std::move(before), kept.remaining_weight_g);
        undo->recorded = plan.record;
        undo->also_undo = on_edit_started_locked(slot_index, *slot, kept);
        slot->assign_filament_fields(kept);
        if (!plan.command.empty()) {
            hold_record_save_locked(slot_index);
        }
        if (plan.record) {
            record_edit_locked(slot_index, plan.recorded ? *plan.recorded : kept);
        }
    }
    if (plan.stored) {
        // The lane waits for the values the printer will echo, not for the ones picked. They are
        // the printer's to change on a linked spool too.
        helix::ams::Observation echoed = helix::ams::user_edit_observation(
            edited, *plan.stored, /*spool_owns_linked_fields=*/false);
        if (plan.stored->product_name != edited.product_name) {
            echoed.product_name = plan.stored->product_name;
        }
        helix::ams::file_pending(lane_id(slot_index), echoed);
    }
    if (!plan.command.empty()) {
        AmsError sent = send_edit(
            slot_index, plan.command, [this, slot_index] { answer_record_save(slot_index); },
            [this, undo](const MoonrakerError& err) {
                if (!err.unanswered()) { // Klipper may still run it
                    undo_edit(undo, err.message);
                }
                answer_record_save(undo->slot_index);
            });
        if (!sent.success()) {
            undo_edit(undo, sent.user_msg);
            answer_record_save(slot_index);
            return sent;
        }
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return plan.left_out.value_or(AmsErrorHelper::success());
}

// Dryer

namespace {
int cycle_key(const DryerInfo& dryer, int unit) {
    return dryer.cycle_id >= 0 ? dryer.cycle_id : unit;
}
} // namespace

DryerInfo AmsEngineBackend::dryer_info_of(int unit) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const std::optional<DryerInfo> dryer = dryer_locked(unit);
    DryerInfo info = dryer.value_or(DryerInfo{.supported = false});
    const auto cycle = dryer_cycles_.find(cycle_key(info, unit));
    if (info.active && info.duration_min <= 0 && cycle != dryer_cycles_.end()) {
        info.duration_min = std::max({0, cycle->second.asked_min, cycle->second.watched.total_min});
    }
    return info;
}

void AmsEngineBackend::watch_dryer_locked(int unit, const DryerInfo& reading) {
    DryerCycle& cycle = dryer_cycles_[cycle_key(reading, unit)];
    cycle.watched = next_chamber_cycle(cycle.watched, true, reading.active, reading.remaining_min);
    if (!reading.active) {
        cycle.asked_min = 0;
    }
}

namespace {
/// What @p request asks for that @p dryer cannot do. Its humidity target is brought inside
/// what the dryer takes.
AmsError dryer_lacks(const DryerInfo& dryer, DryingRequest& request) {
    if (!request.gates.empty() && !dryer.supports_gate_selection) {
        return AmsErrorHelper::not_supported("Drying selected gates");
    }
    if (request.rotate && !dryer.supports_rotation) {
        return AmsErrorHelper::not_supported("Rotating spools while drying");
    }
    if (request.humidity_pct) {
        request.humidity_pct = dryer.humidity_target(*request.humidity_pct);
        if (!request.humidity_pct) {
            return AmsErrorHelper::not_supported("Dryer humidity target");
        }
    }
    return AmsErrorHelper::success();
}
} // namespace

AmsError AmsEngineBackend::start_dryer(DryingRequest request) {
    std::string gcode;
    uint64_t place = 0;
    int key = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = ready_for_locked(Need::Started); !refused.success()) {
            return refused;
        }
        const std::optional<DryerInfo> dryer = dryer_locked(request.unit);
        if (!dryer) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        if (AmsError refused = dryer_lacks(*dryer, request); !refused.success()) {
            return refused;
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
        key = cycle_key(*dryer, request.unit);
    }
    return send_dryer(key, request, place, gcode);
}

AmsError AmsEngineBackend::update_dryer(DryingRequest request) {
    std::string retarget;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const std::optional<DryerInfo> dryer = dryer_locked(request.unit);
        // A change the dryer cannot take while it runs is the caller's to make by a restart.
        if (!dryer || !dryer->active || !dryer->supports_live_temp ||
            (!dryer->supports_live_duration && request.duration_min >= 0)) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        if (!dryer->supports_live_duration) {
            const DryerLimits limits = DryerLimits::of(*dryer);
            if (!dryer_temp_in_range(limits, request.temp_c)) {
                return dryer_refusal_error(
                    {DryerRefusal::Temperature, request.temp_c, request.duration_min}, limits);
            }
            if (AmsError refused =
                    dryer_retarget_gcode_locked(request.unit, request.temp_c, retarget);
                !refused.success()) {
                return refused;
            }
        }
        if (request.temp_c < 0.0f) {
            request.temp_c = dryer->target_temp_c;
        }
        if (request.duration_min < 0) {
            request.duration_min = dryer->remaining_min;
        }
    }
    return retarget.empty() ? start_dryer(std::move(request)) : execute_gcode(retarget);
}

AmsError AmsEngineBackend::stop_dryer(int unit) {
    std::string gcode;
    uint64_t place = 0;
    int key = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = ready_for_locked(Need::Started); !refused.success()) {
            return refused;
        }
        const std::optional<DryerInfo> dryer = dryer_locked(unit);
        if (!dryer) {
            return AmsErrorHelper::not_supported("Dryer");
        }
        if (AmsError refused = dryer_stop_gcode_locked(unit, gcode); !refused.success()) {
            return refused;
        }
        place = ++dryer_commands_;
        key = cycle_key(*dryer, unit);
    }
    return send_dryer(key, std::nullopt, place, gcode);
}

AmsError AmsEngineBackend::stop_dryer_gates(int unit, const std::vector<int>& gates) {
    std::string gcode;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (AmsError refused = ready_for_locked(Need::Started); !refused.success()) {
            return refused;
        }
        const std::optional<DryerInfo> dryer = dryer_locked(unit);
        if (!dryer || !dryer->supports_gate_selection) {
            return AmsErrorHelper::not_supported("Drying selected gates");
        }
        if (AmsError refused = dryer_stop_gates_gcode_locked(unit, gates, gcode);
            !refused.success()) {
            return refused;
        }
    }
    return execute_gcode(gcode);
}

AmsError AmsEngineBackend::send_dryer(int key, const std::optional<DryingRequest>& start,
                                      uint64_t place, const std::string& gcode) {
    return execute_gcode(
        gcode, [this, key, start, place] { settle_dryer(key, start, place, JobOutcome::Ran); },
        [this, key, start, place](const MoonrakerError& err) {
            settle_dryer(key, start, place, job_outcome_of(err));
        },
        /*silent=*/true);
}

void AmsEngineBackend::settle_dryer(int key, const std::optional<DryingRequest>& start,
                                    uint64_t place, std::optional<JobOutcome> outcome) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto cycle = dryer_cycles_.find(key);
        if (cycle != dryer_cycles_.end() && cycle->second.started > place) {
            return; // a newer start has been answered already
        }
        // In doubt the heat is on: only a refused start and a stop that ran count as off.
        if (start) {
            if (outcome == JobOutcome::Refused || outcome == JobOutcome::NotSent) {
                return;
            }
            dryer_cycles_[key] = {{}, start->duration_min, place};
        } else {
            if (outcome != JobOutcome::Ran) {
                return;
            }
            dryer_cycles_.erase(key);
        }
        on_dryer_settled_locked(key, start);
    }
    emit_event(EVENT_STATE_CHANGED);
}

} // namespace helix
