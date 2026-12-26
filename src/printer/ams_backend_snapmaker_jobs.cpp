// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker_internal.h"
#include "ams_device_action_value.h"
#include "ams_error.h"
#include "ams_lane_nouns.h"
#include "ams_state.h"
#include "batch_feed_reconcile.h"
#include "klipper_extruder_naming.h"
#include "lane_translation.h"
#include "snapmaker_channel_state.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <lvgl.h>
#include <optional>
#include <utility>
#include <vector>

namespace helix {

namespace {

/// The firmware's full load of @p head: heat, pick, feed, extrude and purge.
std::string load_head_gcode(int head) {
    return fmt::format("AUTO_FEEDING EXTRUDER={} LOAD=1", head);
}

/// The firmware's full unload of @p head, through the same state machine as a load.
std::string unload_head_gcode(int head) {
    return fmt::format("AUTO_FEEDING EXTRUDER={} UNLOAD=1", head);
}

} // namespace

namespace {
/// What each step projects to, by classify_channel_state()'s phase. Home and Select read as the
/// direction. The step model and the published action both read this.
std::optional<AmsAction> u1_step_action(bool unload, int phase) {
    static constexpr std::array kLoad{AmsAction::LOADING, AmsAction::LOADING, AmsAction::LOADING,
                                      AmsAction::HEATING, AmsAction::LOADING, AmsAction::PURGING};
    static constexpr std::array kUnload{AmsAction::UNLOADING, AmsAction::UNLOADING,
                                        AmsAction::HEATING, AmsAction::UNLOADING};
    const int count = static_cast<int>(unload ? kUnload.size() : kLoad.size());
    if (phase < 0 || phase >= count) {
        return std::nullopt;
    }
    return unload ? kUnload[static_cast<size_t>(phase)] : kLoad[static_cast<size_t>(phase)];
}

/// The batch progress line's verb in the current language.
std::string batch_direction_label(bool load) {
    return load ? lv_tr("Load") : lv_tr("Unload");
}

} // namespace

/// "Load 2 of 4": the head now in progress, from the plan's translated words.
std::string batch_progress_text(const AmsBackendSnapmaker::BatchPlan& plan) {
    return fmt::format("{} {} {} {}", plan.direction_label, plan.cursor + 1, plan.of_label,
                       plan.heads.size());
}

void AmsBackendSnapmaker::refresh_translated_texts() {
    AmsEngineBackend::refresh_translated_texts();
    std::lock_guard<std::mutex> lock(mutex_);
    if (batch_.active) {
        const bool shown = system_info_.operation_detail == batch_progress_text(batch_);
        batch_.direction_label = batch_direction_label(batch_.load);
        batch_.of_label = lv_tr("of");
        if (shown) {
            system_info_.operation_detail = batch_progress_text(batch_);
        }
    }
    if (!channel_fault_text_ || system_info_.operation_detail != channel_fault_text_->shown) {
        channel_fault_text_.reset();
        return;
    }
    ChannelFaultText& text = *channel_fault_text_;
    text.shown = channel_fault_detail(text.from_error_token, text.error, text.op_state,
                                      helix::lane_noun_for(*this, text.lane), text.lane);
    system_info_.operation_detail = text.shown;
}

std::optional<AmsAction> AmsBackendSnapmaker::step_action_locked() const {
    // system_info_.action holds the operation's direction; the step under way
    // is what gets published.
    return u1_step_action(system_info_.action == AmsAction::UNLOADING,
                          system_info_.operation_phase);
}

OperationStepModel AmsBackendSnapmaker::get_operation_step_model(StepOperationType op) const {
    // Each phase_id is the one classify_channel_state() gives for its direction:
    // FILAMENT_BACKEND_SNAPMAKER_U1.md, "The channel_state Feed Machine".
    const bool unload = (op == StepOperationType::UNLOAD);
    OperationStepModel model;
    model.steps.push_back({lv_tr("Home"), 0});
    model.steps.push_back({lv_tr("Select"), 1});
    if (unload) {
        model.steps.push_back({lv_tr("Heat nozzle"), 2, false, /*live_temp=*/true});
        model.steps.push_back({lv_tr("Retract"), 3});
    } else {
        model.steps.push_back({lv_tr("Feed filament"), 2});
        model.steps.push_back({lv_tr("Heat nozzle"), 3, false, /*live_temp=*/true});
        model.steps.push_back({lv_tr("Extrude"), 4});
        model.steps.push_back({lv_tr("Purge"), 5});
    }
    for (int i = 0; i < static_cast<int>(model.steps.size()); ++i) {
        model.steps[static_cast<size_t>(i)].coarse = u1_step_action(unload, i);
    }
    return model;
}

lv_subject_t* AmsBackendSnapmaker::get_operation_step_index_subject(StepOperationType /*op*/) {
    return AmsState::instance().get_ams_operation_phase_subject();
}

// Filament Operations

AmsError AmsBackendSnapmaker::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    switch (want.kind) {
    case JobKind::Load:
        // FEED_AUTO answers OK and does nothing for a head it will not feed, so the reasons it
        // has are given here.
        switch (const auto eligibility = slot_op_eligibility_locked(want.target, /*load=*/true)) {
        case FilamentOpEligibility::FeederUnavailable:
            if (auto_load_off(channel_snapshots_[static_cast<size_t>(want.target)])) {
                return AmsErrorHelper::slot_ineligible(
                    helix::lane_noun_for(*this, want.target), want.target,
                    TR_NOOP("Auto loading is off; turn it on under Print Behavior"));
            }
            [[fallthrough]];
        case FilamentOpEligibility::AlreadyLoaded:
        case FilamentOpEligibility::SensorDisabled:
            return AmsErrorHelper::slot_ineligible(helix::lane_noun_for(*this, want.target),
                                                   want.target,
                                                   filament_op_eligibility_reason(eligibility));
        default:
            break;
        }
        fill_feed_plan(plan, load_head_gcode(want.target), /*load=*/true, want.target);
        break;
    case JobKind::Unload: {
        const int head = want.target < 0 ? system_info_.current_slot : want.target;
        // With no head known, the bare leaf macro unloads the one picked up rather than a guess.
        fill_feed_plan(plan, head < 0 ? "INNER_FILAMENT_UNLOAD" : unload_head_gcode(head),
                       /*load=*/false, head);
        break;
    }
    case JobKind::LoadBatch:
    case JobKind::UnloadBatch: {
        const bool load = want.kind == JobKind::LoadBatch;
        // The script's answer can beat the last head's frame, and the firmware refuses a second
        // ACTION=START until then.
        if (batch_.active) {
            return AmsErrorHelper::busy(
                ams_action_to_string(batch_.load ? AmsAction::LOADING : AmsAction::UNLOADING));
        }
        fill_feed_plan(plan, batch_feed_gcode(want.slots, load, use_batch_macro_), load,
                       want.slots.front());
        plan.done_event = nullptr;
        plan.operations = static_cast<int>(want.slots.size());
        break;
    }
    case JobKind::Select:
    case JobKind::ChangeTool:
        if (AmsError bad = validate_slot_index_locked(want.target); !bad.success()) {
            return bad;
        }
        // HEAD_LABEL_OK: Snapmaker's tools are its heads; T<n> mounts head n
        plan.gcode = fmt::format("T{}", want.target);
        plan.target_slot = want.target;
        plan.refusal_report = RefusalReport::Console;
        break;
    case JobKind::Park:
        if (system_info_.current_tool < 0) {
            return AmsErrorHelper::not_loaded();
        }
        plan.gcode = "PARK_EXTRUDER";
        plan.refusal_report = RefusalReport::Console;
        break;
    default:
        return not_offered(want);
    }
    return AmsErrorHelper::success();
}

void AmsBackendSnapmaker::fill_feed_plan(JobPlan& plan, std::string gcode, bool load,
                                         int slot_index) {
    plan.gcode = std::move(gcode);
    plan.action = load ? AmsAction::LOADING : AmsAction::UNLOADING;
    plan.target_slot = slot_index;
    plan.done_event = load ? kEventLoadComplete : kEventUnloadComplete;
    plan.firmware_phases = true;
    plan.firmware_ends = true;
    plan.refusal_report = RefusalReport::Console;
}

void AmsBackendSnapmaker::on_job_started_locked(const JobRequest& want, const JobPlan& plan) {
    feed_asked_.fill(false);
    if (plan.action != AmsAction::IDLE) {
        const std::vector<int> fed =
            want.slots.empty() ? std::vector<int>{fed_head_locked(plan.target_slot)} : want.slots;
        for (const int head : fed) {
            if (head >= 0 && head < kNumTools) {
                feed_asked_[static_cast<size_t>(head)] = true;
            }
        }
    }
    // A failed channel keeps its state until the next feed, which this is.
    if (job_.reported() == AmsAction::ERROR) {
        job_.report(AmsAction::IDLE);
    }
    if (want.kind == JobKind::LoadBatch || want.kind == JobKind::UnloadBatch) {
        const bool load = want.kind == JobKind::LoadBatch;
        batch_ = BatchPlan{want.slots,      load,
                           /*cursor=*/0,
                           /*active=*/true, batch_direction_label(load),
                           lv_tr("of")};
    }
}

void AmsBackendSnapmaker::on_unseen_job_locked(const JobRequest& want, const JobPlan& plan) {
    // Set ahead of the send: the old head docks before the new one reports.
    pending_tool_ = want.kind == JobKind::Park ? -1 : plan.target_slot;
    pending_until_ = std::chrono::steady_clock::now() + kToolChangeWindow;
}

JobVerdict AmsBackendSnapmaker::judge_job_locked(const JobPlan& /*plan*/, JobOutcome /*outcome*/) {
    // A failed channel already shows its own words, which stay.
    return job_.reported() == AmsAction::ERROR ? JobVerdict{JobVerdict::Kind::Failed, {}}
                                               : JobVerdict{};
}

void AmsBackendSnapmaker::on_job_ended_locked(JobKind kind, const JobPlan& plan,
                                              JobOutcome outcome) {
    if (outcome == JobOutcome::Ran) {
        return;
    }
    if (plan.action == AmsAction::IDLE) {
        if (plan.target_slot >= 0 && plan.target_slot == pending_tool_ &&
            outcome != JobOutcome::Unanswered) {
            pending_tool_ = -1;
        }
        return;
    }
    feed_asked_.fill(false);
    if (kind == JobKind::Load && plan.action == AmsAction::LOADING) {
        mark_load_unconfirmed_locked(fed_head_locked(plan.target_slot),
                                     "the load's command did not succeed");
    }
    // A batch whose heads all finished has nothing left to end: ACTION=END then would put back
    // the targets of its START over whatever was heated since.
    if (batch_.active) {
        spdlog::warn("{} batch script failed at head {}: clearing the firmware batch interlock",
                     backend_log_tag(), batch_.heads[batch_.cursor]);
        forget_batch_locked();
        lifetime_.token().defer("AmsBackendSnapmaker::end_batch", [this] { end_firmware_batch(); });
    }
}

std::chrono::seconds AmsBackendSnapmaker::action_budget(AmsAction action) const {
    // A hand feed waits on the user for as long as they take, and the head is held meanwhile.
    const bool hand_feed =
        std::any_of(channel_snapshots_.begin(), channel_snapshots_.end(), [](const auto& channel) {
            return channel.state.rfind("manual_sta_", 0) == 0 &&
                   helix::snapmaker::channel_state_in_progress(channel.state);
        });
    return hand_feed ? std::chrono::hours(24 * 7) : AmsEngineBackend::action_budget(action);
}

bool AmsBackendSnapmaker::unload_heats_hotend(int slot_index) const {
    if (slot_index < 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        slot_index = system_info_.current_slot;
    }
    // No slot means the bare leaf macro, which does not heat.
    return slot_index >= 0 && supports_auto_heat_on_unload();
}

std::string AmsBackendSnapmaker::batch_feed_gcode(const std::vector<int>& slots, bool load,
                                                  bool use_batch_macro) {
    const char* dir = load ? "LOAD=1" : "UNLOAD=1";
    if (!use_batch_macro) {
        std::string chain;
        for (int slot : slots) {
            if (!chain.empty()) {
                chain += '\n';
            }
            chain += fmt::format("AUTO_FEEDING EXTRUDER={} {}", slot, dir);
        }
        return chain;
    }

    // START saves every hotend target and raises the `doing` interlock, which refuses a print
    // start; END restores or zeroes the targets and clears it. NEXT_EXTRUDER is the head to
    // preheat meanwhile.
    std::string chain = "AUTO_FEEDING_BATCH ACTION=START";
    for (size_t i = 0; i < slots.size(); ++i) {
        chain += fmt::format("\nAUTO_FEEDING_BATCH ACTION=DOING EXTRUDER={} {}", slots[i], dir);
        if (i + 1 < slots.size()) {
            chain += fmt::format(" NEXT_EXTRUDER={}", slots[i + 1]);
        }
    }
    chain += '\n';
    chain += batch_feeding::kEndGcode;
    return chain;
}

AmsBackendSnapmaker::BatchPlan AmsBackendSnapmaker::batch_plan() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return batch_;
}

void AmsBackendSnapmaker::end_firmware_batch() {
    bool use_batch_macro;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        use_batch_macro = use_batch_macro_;
    }
    if (!use_batch_macro) {
        return; // no interlock exists on this firmware
    }
    execute_gcode(batch_feeding::kEndGcode);
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
