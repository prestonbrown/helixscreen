// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs jobs: what a load, unload, change or bypass switch sends, and what it left behind.

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_internal.h"
#include "ams_bypass_policy.h"
#include "calibration_history_store.h"
#include "filament_op_dispatch.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "lvgl.h"
#include "macro_param_cache.h"
#include "system/telemetry_manager.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <optional>
#include <string>
#include <utility>

#include "hv/json.hpp"

namespace helix::printer {

AmsError firmware_slot_unknown(int bay) {
    return AmsError(AmsResult::INVALID_SLOT,
                    "Slot " + std::to_string(bay) + " not known to the box firmware",
                    lv_tr("Invalid tool/slot"),
                    lv_tr("It has not reported its slots yet. Try again in a moment."), bay);
}

int AmsBackendCfs::firmware_slot_locked(int bay) const {
    if (system_info_.slot_absent(bay)) {
        return -1;
    }
    return macro_variant_ != CfsMacroVariant::Fork || system_info_.slot_exists(bay) ? bay : -1;
}

bool AmsBackendCfs::flat_schema_verified() const {
    // A flat box of unknown make may define none of our commands.
    return schema_ != CfsSchema::Flat || macro_variant_ == CfsMacroVariant::Fork;
}

AmsError AmsBackendCfs::reject_if_flat_schema(const char* operation) const {
    if (flat_schema_verified()) {
        return AmsErrorHelper::success();
    }
    spdlog::warn("[AMS CFS] {} refused — unrecognized flat box module, no verified dialect",
                 operation);
    return AmsErrorHelper::not_supported(std::string(operation) + " on this firmware's CFS module");
}

AmsError AmsBackendCfs::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    // A refusal comes as a `!!` line, which on stock firmware is coded: GcodeErrorRouter decodes
    // it with its unit and slot.
    plan.refusal_report = RefusalReport::Console;
    switch (want.kind) {
    case JobKind::Load:
        return plan_load_locked(want.target, plan);
    case JobKind::Unload: {
        if (AmsError refused = reject_if_flat_schema("Unload"); !refused.success()) {
            return refused;
        }
        if (AmsError refused = refuse_uncalibrated_cut_locked(); !refused.success()) {
            return refused;
        }
        // A bay's retract is keyed on its TNN and does nothing with the box stood down, so the
        // external spool has a script of its own. box.py picks that branch itself.
        const auto& macros = helix::MacroParamCache::instance();
        const bool bypass =
            want.target == helix::ui::kExternalSpoolSlot && macro_variant_ != CfsMacroVariant::Fork;
        plan.gcode = bypass ? bypass_unload_gcode(macro_variant_, macros.has_macro("quit_material"))
                            : unload_gcode(macro_variant_);
        plan_filament_move(AmsAction::UNLOADING, plan);
        return AmsErrorHelper::success();
    }
    case JobKind::ChangeTool:
        return plan_tool_change_locked(want.target, plan);
    case JobKind::Recover:
        plan.gcode = recover_gcode(macro_variant_);
        // RESUME, queued behind a running script, would restart the print unattended.
        plan.needs_idle = macro_variant_ != CfsMacroVariant::K2;
        return AmsErrorHelper::success();
    case JobKind::Reset:
        plan.gcode = reset_gcode(macro_variant_);
        plan.needs_idle = true;
        return plan.gcode.empty() ? not_offered(want) : AmsErrorHelper::success();
    case JobKind::Cancel:
        plan.gcode = "CANCEL_PRINT";
        plan.needs_idle = true;
        return AmsErrorHelper::success();
    case JobKind::BypassOn:
        return plan_bypass_on_locked(plan);
    case JobKind::BypassOff:
        return plan_bypass_off_locked(plan);
    case JobKind::Select: // the CFS loads directly
    case JobKind::LoadMeasured:
    case JobKind::LoadBatch:
    case JobKind::UnloadBatch:
    case JobKind::Eject:
    case JobKind::Park:
        break;
    }
    return not_offered(want);
}

void AmsBackendCfs::plan_filament_move(AmsAction action, JobPlan& plan) const {
    plan.action = action;
    plan.firmware_phases = true;
    plan.nozzle_done = true;
    plan.heats_nozzle = true;
    if (macro_variant_ == CfsMacroVariant::Fork) {
        // box.py homes by itself, and its commands have no envelope. The fault its module latches
        // says more than its console line.
        plan.refusal_report = RefusalReport::Job;
        return;
    }
    plan.home_first = true;
    // Restoring a state no SAVE made is an error, so each goes out by itself.
    plan.unwind = {"BOX_RESTORE_FAN", "RESTORE_GCODE_STATE NAME=helix_cfs_load"};
}

AmsError AmsBackendCfs::plan_load_locked(int slot_index, JobPlan& plan) const {
    if (AmsError refused = reject_if_flat_schema("Load"); !refused.success()) {
        return refused;
    }
    // With filament in the toolhead a load is a swap, which cuts first.
    if (AmsError refused = refuse_uncalibrated_cut_locked(); !refused.success()) {
        return refused;
    }
    plan_filament_move(AmsAction::LOADING, plan);
    if (slot_index == helix::ui::kExternalSpoolSlot) {
        plan.gcode = bypass_load_gcode(
            macro_variant_, helix::MacroParamCache::instance().has_macro("load_material"));
        return AmsErrorHelper::success();
    }
    const int firmware_slot = firmware_slot_locked(slot_index);
    plan.gcode = load_gcode(firmware_slot, macro_variant_, fork_select_slot_);
    if (plan.gcode.empty()) {
        return firmware_slot < 0 ? firmware_slot_unknown(slot_index)
                                 : AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                                slot_index_bound_locked() - 1);
    }
    // A declared bypass stood the box down, and no bay feeds until it is armed again. In the
    // same script, so it cannot land after the feed it enables.
    if (bypass_declared_ && schema_ != CfsSchema::Flat) {
        plan.gcode = "BOX_ENABLE_CFS_PRINT ENABLE=1\n" + plan.gcode;
    }
    return AmsErrorHelper::success();
}

std::string AmsBackendCfs::uncalibrated_cutter_reason_locked() const {
    // box_change.py's _cutter_ready(): without cut_pos_x the unload and the swap skip the cut
    // and pull on filament still held at the nozzle. An empty toolhead has nothing to cut.
    if (macro_variant_ != CfsMacroVariant::Fork || configured_cut_position_ != false ||
        !system_info_.filament_loaded || cut_position_saved_.load(std::memory_order_relaxed)) {
        return {};
    }
    // The module takes the new position at once; configfile shows it only
    // after Klipper's next restart.
    if (helix::calibration::CalibrationHistory::instance().recorded_this_session("cutter")) {
        return {};
    }
    // CALIBRATE_CUT_POS refuses while filament is loaded, so it comes out by hand. A calibration
    // from before this app started shows only after a Klipper restart.
    return lv_tr("The cutter is not calibrated. Pull the filament out of the toolhead by hand, "
                 "then run Calibration > Cutter position. Just calibrated it? Restart Klipper "
                 "to load the position.");
}

AmsError AmsBackendCfs::refuse_uncalibrated_cut_locked() const {
    std::string reason = uncalibrated_cutter_reason_locked();
    if (reason.empty()) {
        return AmsErrorHelper::success();
    }
    return AmsError(AmsResult::WRONG_STATE, "Cutter position not calibrated", std::move(reason),
                    "");
}

HeadFilamentOps AmsBackendCfs::head_filament_ops(int head) const {
    HeadFilamentOps ops = AmsBackend::head_filament_ops(head);
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::string reason = uncalibrated_cutter_reason_locked(); !reason.empty()) {
        ops.load = FilamentOpSupport::Unavailable;
        ops.unload = FilamentOpSupport::Unavailable;
        ops.load_reason = reason;
        ops.unload_reason = std::move(reason);
    }
    return ops;
}

AmsError AmsBackendCfs::plan_tool_change_locked(int tool, JobPlan& plan) const {
    if (AmsError refused = reject_if_flat_schema("Tool change"); !refused.success()) {
        return refused;
    }
    const int firmware_slot = firmware_slot_locked(tool);
    const bool swaps = needs_unload_before_load(system_info_, tool);
    if (AmsError refused = swaps ? refuse_uncalibrated_cut_locked() : AmsErrorHelper::success();
        !refused.success()) {
        return refused;
    }
    // `tool` is a key of the firmware's T0-T15 table, which can sit high while fewer units are
    // attached, so what the builders can encode is its only bound.
    plan.gcode = swaps ? swap_gcode(firmware_slot, macro_variant_, fork_select_slot_)
                       : load_gcode(firmware_slot, macro_variant_, fork_select_slot_);
    if (plan.gcode.empty()) {
        constexpr int kLastEncodableSlot = 15;
        return firmware_slot < 0
                   ? firmware_slot_unknown(tool)
                   : AmsErrorHelper::invalid_slot(lane_noun(), tool, kLastEncodableSlot);
    }
    plan_filament_move(AmsAction::LOADING, plan);
    return AmsErrorHelper::success();
}

void AmsBackendCfs::on_job_started_locked(const JobRequest& want, const JobPlan& plan) {
    phase_tracker_ = PhaseTracker{};
    phase_tracker_.intent = plan.action;
    phase_tracker_.started_with_filament = system_info_.filament_loaded;
    phase_tracker_.bypass_unload = want.kind == JobKind::Unload &&
                                   want.target == helix::ui::kExternalSpoolSlot &&
                                   macro_variant_ != CfsMacroVariant::Fork;
    phase_fault_ = PhaseVerdict::Ok;
    box_user_step_.reset();
    user_stop_text_.clear();
    acknowledged_box_fault_.reset();
    box_stop_predates_dispatch_ = box_operation_ && !box_operation_->running;
    if (want.kind == JobKind::Load || want.kind == JobKind::ChangeTool) {
        system_info_.current_slot = want.target;
        apply_seated_slot_stamp_locked();
    }
    // The load's script arms the box again.
    if (want.kind == JobKind::Load && want.target >= 0 && schema_ != CfsSchema::Flat) {
        declare_bypass_locked(false);
    }
    system_info_.operation_detail = box_line_locked();
    report_phase_locked();
}

JobVerdict AmsBackendCfs::judge_job_locked(const JobPlan& plan, JobOutcome outcome) {
    if (plan.action == AmsAction::IDLE) {
        return {};
    }
    const PhaseTracker phase = std::exchange(phase_tracker_, PhaseTracker{});
    switch (outcome) {
    case JobOutcome::NotSent:
        // Where this app homes first, the homing's own error is on screen.
        return plan.home_first ? JobVerdict{JobVerdict::Kind::Stopped, {}} : JobVerdict{};
    case JobOutcome::Lost:
        return {};
    case JobOutcome::Refused:
        // The module words a fault it latched better than Klipper words the refusal.
        return box_fault_ ? JobVerdict{JobVerdict::Kind::Failed, box_fault_->text} : JobVerdict{};
    case JobOutcome::Ran:
    case JobOutcome::Unanswered:
        break;
    }
    if (box_operation_ && !box_operation_->running && !box_stop_predates_dispatch_) {
        // The module stopped the command and said why, which outranks the toolhead switch.
        return {JobVerdict::Kind::Stopped, {}};
    }
    if (box_user_step_) {
        note_user_stop_locked();
        return {JobVerdict::Kind::Stopped, {}};
    }
    // The BOX_* commands queue a failure instead of raising it, so the script runs through while
    // nothing moved. The toolhead switch is the one witness the box cannot fake.
    const PhaseVerdict verdict = verify_phase_outcome(phase.intent, filament_sensor_seen_,
                                                      last_filament_detected_, phase.bypass_unload);
    // filament_useup can be stale (set by a runout, cleared only by a successful extrude), so it
    // only words the fault.
    phase_fault_spool_used_up_ = system_info_.filament_runout;
    phase_fault_text_ = phase_verdict_message(verdict, phase_fault_spool_used_up_);
    if (phase_fault_text_.empty()) {
        return {};
    }
    phase_fault_ = verdict;
    return {JobVerdict::Kind::Failed, phase_fault_text_};
}

void AmsBackendCfs::on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) {
    if (plan.action != AmsAction::IDLE) {
        // A command still on show here has ended too: only its last frame is on its way.
        const bool ended = box_operation_running_locked() && user_stop_text_.empty();
        system_info_.operation_detail = ended ? "" : box_line_locked();
        return;
    }
    if (plan.gcode.empty()) {
        return; // the bypass was off already
    }
    const bool ran = outcome == JobOutcome::Ran || outcome == JobOutcome::Unanswered;
    const bool never_ran = outcome == JobOutcome::Refused || outcome == JobOutcome::NotSent;
    // enable_bypass() declared it at the send. A load since then has withdrawn it, which a late
    // ok to the older command does not undo.
    if ((kind == JobKind::BypassOn && never_ran) || (kind == JobKind::BypassOff && ran)) {
        declare_bypass_locked(false);
    }
}

void AmsBackendCfs::on_klipper_restarted() {
    AmsEngineBackend::on_klipper_restarted();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        phase_tracker_ = PhaseTracker{};
        drop_box_operation_locked();
    }
    // The cleared step list and phase reach the UI on this event.
    emit_event(EVENT_STATE_CHANGED);
    // Discovery runs again on every Klipper start, and the address table may
    // have changed with the SAVE_CONFIG that restarted it.
    begin_unit_settle();
}

AmsError AmsBackendCfs::do_cancel() {
    AmsError sent = AmsEngineBackend::do_cancel();
    if (sent.success()) {
        TelemetryManager::instance().notify_print_cancel_requested();
    }
    return sent;
}

void AmsBackendCfs::persist_bypass_declared_locked(bool declared) {
    if (!override_store_) {
        return;
    }
    // Until a read returns it, the write fails, or a read issued after the ack says otherwise: an
    // older read cannot flip the toggle, and a later write from another screen still wins.
    bypass_declared_unconfirmed_ = declared;
    bypass_write_acked_at_read_.reset();
    const auto settled = [this, token = lifetime_.token(), tag = backend_log_tag(),
                          declared](bool ok, const std::string& err) {
        if (ok) {
            token.defer("AmsBackendCfs::bypass_declaration_acked", [this, declared]() {
                std::lock_guard<std::mutex> lock(mutex_);
                if (bypass_declared_unconfirmed_ == declared) {
                    bypass_write_acked_at_read_ = bypass_reads_issued_;
                }
            });
            return;
        }
        spdlog::warn("{} bypass declaration {} not saved: {}", tag, declared ? "made" : "withdrawn",
                     err);
        token.defer("AmsBackendCfs::bypass_declaration_failed", [this, declared]() {
            std::lock_guard<std::mutex> lock(mutex_);
            if (bypass_declared_unconfirmed_ == declared) {
                bypass_declared_unconfirmed_.reset();
            }
        });
    };
    // Withdrawn is written as false, never deleted: the key is read on every
    // poll, and Moonraker logs each get of a missing key as a request error.
    override_store_->save_key_async(kBypassDeclaredKey, declared, settled);
}

void AmsBackendCfs::refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) {
    uint64_t read = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        read = ++bypass_reads_issued_;
    }
    store.load_key_async(kBypassDeclaredKey, [this, token = lifetime_.token(),
                                              read](nlohmann::json value) {
        token.defer("AmsBackendCfs::adopt_bypass_declaration", [this, value, read]() {
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                changed =
                    adopt_bypass_declaration_locked(value.is_boolean() && value.get<bool>(), read);
                // A missing key is written once, as false: Moonraker logs every read of a missing
                // key as an error. That is no declaration of ours, so another client's true is
                // still adopted.
                if (!value.is_null()) {
                    bypass_key_seeded_ = false;
                } else if (!bypass_key_seeded_ && !bypass_declared_ && override_store_) {
                    bypass_key_seeded_ = true;
                    // A failed seed is tried again by the next poll.
                    override_store_->save_key_async(
                        kBypassDeclaredKey, false,
                        [this, token = lifetime_.token()](bool ok, const std::string&) {
                            if (ok) {
                                return;
                            }
                            token.defer("AmsBackendCfs::bypass_seed_failed", [this]() {
                                std::lock_guard<std::mutex> lock(mutex_);
                                bypass_key_seeded_ = false;
                            });
                        });
                }
            }
            if (changed) {
                emit_event(EVENT_STATE_CHANGED);
            }
        });
    });
}

void AmsBackendCfs::declare_bypass_locked(bool declared) {
    if (bypass_declared_ == declared) {
        return;
    }
    spdlog::info("[AMS CFS] Bypass declaration {}", declared ? "made" : "withdrawn");
    bypass_declared_ = declared;
    persist_bypass_declared_locked(declared);
    // Withdrawn with the external filament still at the switch, bypass stays engaged until the
    // user pulls it free.
    derive_stock_bypass_locked();
}

AmsError AmsBackendCfs::plan_bypass_on_locked(JobPlan& plan) const {
    plan.needs_idle = true;
    // With no unit on the bus the external spool is the only path: there is
    // nothing to stand down. Reachable only through the force override.
    if (system_info_.external_spool_only) {
        return AmsErrorHelper::not_supported("Bypass with no CFS unit");
    }
    if (!helix::bypass_available_for(system_info_)) {
        return AmsError(AmsResult::NOT_SUPPORTED, "Bypass not supported",
                        lv_tr("No verified bypass command for this CFS firmware"), "");
    }
    // The sidebar unloads first; any other caller would strand bay filament behind the
    // external feed.
    if (system_info_.filament_loaded && system_info_.current_slot >= 0) {
        return AmsError(AmsResult::WRONG_STATE, "Filament is loaded",
                        lv_tr("Unload the CFS filament before enabling bypass"), "");
    }
    if (schema_ == CfsSchema::Flat) {
        // Selecting the external slot heats, moves to the wastebin, then waits (EXTERNAL_WAIT,
        // 30 s in box.py) for the user to insert filament before it feeds.
        if (macro_variant_ != CfsMacroVariant::Fork || external_slot_index_ < 0) {
            return AmsError(AmsResult::NOT_SUPPORTED, "Bypass not supported",
                            lv_tr("This CFS firmware exposes no external spool slot"), "");
        }
        plan.gcode = fork_slot_gcode(external_slot_index_, fork_select_slot_);
        plan_filament_move(AmsAction::LOADING, plan);
        return AmsErrorHelper::success();
    }
    // Stock has no command that loads from the holder: the user feeds by hand. The box stands down
    // all the same, or a tool change or a runout would drive bay filament into the same tube.
    plan.gcode = "BOX_ENABLE_CFS_PRINT ENABLE=0";
    return AmsErrorHelper::success();
}

AmsError AmsBackendCfs::enable_bypass() {
    AmsError sent = AmsEngineBackend::enable_bypass();
    if (sent.success() && schema_ != CfsSchema::Flat) {
        // Declared from the send: the caller loads the external spool next, and that asks
        // whether bypass is on.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            declare_bypass_locked(true);
        }
        emit_event(EVENT_STATE_CHANGED);
    }
    return sent;
}

AmsError AmsBackendCfs::plan_bypass_off_locked(JobPlan& plan) const {
    plan.needs_idle = true;
    if (system_info_.external_spool_only) {
        return AmsErrorHelper::not_supported("Bypass with no CFS unit");
    }
    if (!bypass_active_locked()) {
        return AmsErrorHelper::success();
    }
    if (schema_ == CfsSchema::Flat) {
        // From loaded_slot the module picks its external branch: heat, retract, cut, pull clear,
        // and wait for the user to remove the filament. Without a cut position it skips the cut.
        if (AmsError refused = refuse_uncalibrated_cut_locked(); !refused.success()) {
            return refused;
        }
        plan.gcode = unload_gcode(macro_variant_);
        plan_filament_move(AmsAction::UNLOADING, plan);
        return AmsErrorHelper::success();
    }
    // The declaration stands until Klipper has run this: a box left stood down with nothing
    // declared would feed no print, and a second disable would find nothing to undo.
    plan.gcode = "BOX_ENABLE_CFS_PRINT ENABLE=1";
    return AmsErrorHelper::success();
}

std::optional<SlotInfo> AmsBackendCfs::external_spool_reading() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return external_spool_reading_;
}

bool AmsBackendCfs::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bypass_active_locked();
}

bool AmsBackendCfs::bypass_active_locked() const {
    // Fork: firmware-reported (loaded_slot named the external entry). Stock: the declaration or
    // the sensor-derived sentinel. With no unit the external spool is the only path.
    return system_info_.current_slot == -2 || bypass_declared_ || system_info_.external_spool_only;
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
