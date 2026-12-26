// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs operations: what the box or our own script is doing, and whether it did what it
// was asked.

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_internal.h"
#include "ams_state.h"
#include "cfs_status_parse.h"
#include "core/subject.h"
#include "lvgl.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "temperature_rules.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <optional>
#include <string>
#include <utility>

#include "hv/json.hpp"

namespace helix::printer {

void AmsBackendCfs::note_operation_pending() {
    std::lock_guard<std::mutex> lock(mutex_);
    acknowledged_box_fault_ = box_fault_;
    if (!phase_fault_stands_locked()) {
        clear_failure_locked();
    }
    report_box_locked();
}

void AmsBackendCfs::note_operation_abandoned() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!acknowledged_box_fault_) {
            return;
        }
        acknowledged_box_fault_.reset();
        report_box_locked();
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendCfs::apply_box_fault_locked(const BoxFrame& f) {
    if (!f.is_flat) {
        return;
    }
    const bool changed = box_fault_ != f.box_fault;
    box_fault_ = f.box_fault;
    if (box_fault_ != acknowledged_box_fault_) {
        acknowledged_box_fault_.reset();
    }
    if (changed) {
        spdlog::info("{} Box fault: {}", backend_log_tag(), box_fault_ ? box_fault_->text : "none");
        // A refused command took its words from the fault that stood then.
        if (!phase_fault_stands_locked() && !(box_fault_ && job_holds_machine(last_lifecycle_))) {
            job_.clear_failure();
        }
    }
    report_box_locked();
}

namespace {

AmsAction box_direction(cfs::BoxOperationKind kind) {
    return kind == cfs::BoxOperationKind::Unload ? AmsAction::UNLOADING : AmsAction::LOADING;
}

} // namespace

std::string AmsBackendCfs::box_line_locked() const {
    if (!user_stop_text_.empty() || !box_operation_) {
        return user_stop_text_;
    }
    if (!box_operation_->running) {
        return box_operation_->message;
    }
    const int active = box_operation_->active_index;
    const bool pulls =
        active >= 0 && box_operation_->steps[static_cast<size_t>(active)] == cfs::BoxStepName::Pull;
    return pulls ? TR_NOOP("Pull the filament out by hand") : "";
}

void AmsBackendCfs::report_box_locked() {
    system_info_.operation_detail = box_line_locked();
    if (box_operation_running_locked()) {
        report_action_locked(box_direction(box_operation_->kind));
        return;
    }
    if (job_.running()) {
        report_phase_locked();
        return;
    }
    // In a print the module pauses the job and states what it needs. A fault the user is
    // retrying past waits for that operation to end.
    if (box_fault_ && !acknowledged_box_fault_ && !job_holds_machine(last_lifecycle_)) {
        system_info_.operation_detail = box_fault_->text;
        report_action_locked(AmsAction::ERROR);
        return;
    }
    report_action_locked(AmsAction::IDLE);
}

// Sub-phases of our own scripts
//
// A stock box does not name its step, so it is read off the toolhead switch and the nozzle target:
// the switch clears when the cut is done and trips when the new filament arrives, and a target well
// above where heating ended is the purge. A box that publishes `operation` names its own
// (apply_box_operation()).

namespace {

/// Label, projected action and live-temperature flag of a step the module names.
struct BoxStepLook {
    const char* label;
    std::optional<AmsAction> action; ///< nullopt: the operation's direction
    bool live_temp;
};

/// @p cooling: a temperature step that brings the nozzle down to the print temperature.
BoxStepLook box_step_look(cfs::BoxStepName name, bool cooling) {
    using cfs::BoxStepName;
    switch (name) {
    case BoxStepName::Heat:
        return {lv_tr("Heat nozzle"), AmsAction::HEATING, true};
    case BoxStepName::Cut:
        return {lv_tr("Cut filament"), AmsAction::CUTTING, false};
    // Retracts through the box, or after a runout purges the tail out through
    // the nozzle (_eject_tail): the frame does not say which.
    case BoxStepName::Unload:
        return {lv_tr("Unload filament"), AmsAction::UNLOADING, false};
    // The extruder lets go and the module waits for the user to pull the
    // filament out: nothing moves on its own.
    case BoxStepName::Pull:
        return {lv_tr("Pull out by hand"), AmsAction::UNLOADING, false};
    case BoxStepName::Insert:
        return {lv_tr("Insert filament"), AmsAction::LOADING, false};
    case BoxStepName::Load:
        return {lv_tr("Feed filament"), AmsAction::LOADING, false};
    case BoxStepName::Purge:
        return {lv_tr("Purge"), AmsAction::PURGING, false};
    // The wait for the print's own temperature after a purge at the hotter of the two.
    case BoxStepName::Temperature:
        if (cooling) {
            return {lv_tr("Cool nozzle"), std::nullopt, true};
        }
        return {lv_tr("Heat nozzle"), AmsAction::HEATING, true};
    // The toolhead going back to the print: it only positions the machine.
    case BoxStepName::Return:
        return {lv_tr("Resume"), std::nullopt, false};
    }
    return {"", std::nullopt, false};
}

} // namespace

int AmsBackendCfs::box_shown_step_locked() const {
    if (!box_operation_running_locked()) {
        return -1;
    }
    const auto& op = *box_operation_;
    if (op.active_index >= 0) {
        return op.active_index;
    }
    // _start_heat_home_and_wait: M104, then HOME_IF_NEEDED, then the heat step.
    return op.nothing_started && op.steps.front() == cfs::BoxStepName::Heat ? 0 : -1;
}

std::optional<AmsAction> AmsBackendCfs::step_action_locked() const {
    const int shown = box_shown_step_locked();
    if (shown < 0) {
        return std::nullopt;
    }
    const auto& op = *box_operation_;
    return box_step_look(op.steps[static_cast<size_t>(shown)], box_temperature_cooling_)
        .action.value_or(box_direction(op.kind));
}

helix::OperationStepModel AmsBackendCfs::get_operation_step_model(StepOperationType /*op*/) const {
    std::lock_guard<std::mutex> lock(mutex_);
    helix::OperationStepModel model;
    if (!box_operation_running_locked()) {
        return model;
    }
    int index = 0;
    for (const cfs::BoxStepName step : box_operation_->steps) {
        const BoxStepLook look = box_step_look(step, box_temperature_cooling_);
        model.steps.push_back({look.label, index++, false, look.live_temp,
                               look.action.value_or(box_direction(box_operation_->kind))});
    }
    return model;
}

lv_subject_t* AmsBackendCfs::get_operation_step_index_subject(StepOperationType /*op*/) {
    return AmsState::instance().get_ams_operation_phase_subject();
}

std::optional<StepOperationType> AmsBackendCfs::running_step_operation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!box_operation_running_locked()) {
        return std::nullopt;
    }
    switch (box_operation_->kind) {
    case cfs::BoxOperationKind::Load:
    case cfs::BoxOperationKind::Resume:
        return StepOperationType::LOAD_FRESH;
    case cfs::BoxOperationKind::Change:
    case cfs::BoxOperationKind::Runout:
        return StepOperationType::LOAD_SWAP;
    case cfs::BoxOperationKind::Unload:
        return StepOperationType::UNLOAD;
    case cfs::BoxOperationKind::Unknown:
        break;
    }
    return std::nullopt;
}

void AmsBackendCfs::apply_box_operation(const nlohmann::json& operation) {
    box_operation_reported_.store(true, std::memory_order_relaxed);
    const std::optional<cfs::BoxOperation> parsed = cfs::parse_box_operation(operation);

    std::lock_guard<std::mutex> lock(mutex_);
    if (parsed) {
        for (const std::string& name : parsed->unknown_steps) {
            if (box_unknown_steps_logged_.insert(name).second) {
                spdlog::warn("{} box.operation names a step this build does not know: '{}'; the "
                             "step bar leaves it out",
                             backend_log_tag(), name);
            }
        }
    }

    // His module waits within 2 degrees of the print temperature (TEMP_TOLERANCE).
    constexpr double kBoxTempToleranceC = 2.0;
    const auto temperature_active = [](const std::optional<cfs::BoxOperation>& op) {
        return op && op->running && op->active_index >= 0 &&
               op->steps[static_cast<size_t>(op->active_index)] == cfs::BoxStepName::Temperature;
    };
    const bool was_cooling = box_temperature_cooling_;
    if (!parsed || !parsed->running) {
        box_temperature_cooling_ = false;
    } else {
        const auto first_temperature =
            std::find(parsed->steps.begin(), parsed->steps.end(), cfs::BoxStepName::Temperature);
        const int temperature_at =
            first_temperature == parsed->steps.end()
                ? -1
                : static_cast<int>(first_temperature - parsed->steps.begin());
        if (temperature_at < 0 || parsed->active_index < temperature_at) {
            // Not reached yet: a new command, even one whose null fell between polls.
            box_temperature_cooling_ = false;
        } else if (temperature_active(parsed) && !temperature_active(box_operation_)) {
            // _wait_for_temperature_target decides once, as the step starts; a
            // heat-up that overshoots later is still a heat-up.
            box_temperature_cooling_ =
                parsed->active_temperature &&
                last_extruder_temp_deci_ >
                    helix::units::to_decidegrees(*parsed->active_temperature + kBoxTempToleranceC);
        }
    }

    // The list on offer is the running command's; a stopped one offers none.
    const auto shown = [](const std::optional<cfs::BoxOperation>& op) {
        return op && op->running ? std::make_optional(std::make_pair(op->kind, op->steps))
                                 : std::nullopt;
    };
    if (shown(box_operation_) != shown(parsed) || was_cooling != box_temperature_cooling_) {
        ++box_operation_revision_;
    }
    const bool was_stopped = box_operation_ && !box_operation_->running;
    const bool new_message = parsed && (!was_stopped || parsed->message != box_operation_->message);
    // A command this app did not send: a print's tool change, a macro, the box's own screen.
    const bool ran_alone = !job_.running() && ams_action_is_busy(job_.reported());
    if (parsed && (parsed->running || (was_stopped && parsed->elapsed < box_operation_->elapsed))) {
        box_stop_predates_dispatch_ = false;
    }
    box_operation_ = parsed;
    const bool running = box_operation_running_locked();
    system_info_.operation_phase = box_shown_step_locked();
    spdlog::debug("{} box.operation {} steps={} active={} revision={}", backend_log_tag(),
                  parsed ? (running ? "running" : "stopped") : "none",
                  parsed ? parsed->steps.size() : size_t{0}, parsed ? parsed->active_index : -1,
                  box_operation_revision_);

    const bool error_since_frame =
        box_error_lines_.load(std::memory_order_relaxed) != box_error_lines_at_frame_;
    if (running) {
        job_.mark_stopped(false);
        user_stop_text_.clear();
        box_error_lines_at_frame_ = box_error_lines_.load(std::memory_order_relaxed);
        // The step is still ahead in the last running frame (BoxUserStep). In a print, the stopped
        // frame can come after the script's answer.
        box_user_step_.reset();
        if (box_operation_->kind != cfs::BoxOperationKind::Unload) {
            for (size_t i = 0; i < box_operation_->steps.size(); ++i) {
                const cfs::BoxStepName name = box_operation_->steps[i];
                if ((name == cfs::BoxStepName::Pull || name == cfs::BoxStepName::Insert) &&
                    !box_operation_->done[i]) {
                    box_user_step_ = BoxUserStep{name, box_operation_->target};
                    break;
                }
            }
        }
    } else if (parsed) {
        // Stopped in a print: the module pauses the job and keeps the command on show with what
        // it needs until RESUME or the job's end.
        box_user_step_.reset();
        if (phase_fault_stands_locked()) {
            // The toolhead switch only guessed at why.
            clear_failure_locked();
        }
        if (new_message) {
            spdlog::info("{} box.operation stopped: {}", backend_log_tag(),
                         parsed->message.empty() ? "(no message)" : parsed->message);
        }
        if (!box_stop_predates_dispatch_ || !job_.running()) {
            job_.mark_stopped(true);
        }
    } else if (ran_alone) {
        // Outside a print a failure ends on null like a success, and only its `!!` line, sent
        // after the command ended, tells them apart. Warnings come before the last frame.
        if (box_user_step_ && !error_since_frame) {
            note_user_stop_locked();
            job_.mark_stopped(true);
        } else if (error_since_frame) {
            job_.mark_stopped(true);
        }
    }
    report_box_locked();
}

void AmsBackendCfs::note_user_stop_locked() {
    const BoxUserStep stop = *box_user_step_;
    box_user_step_.reset();
    // In a print the module pauses and states its own instruction (the stopped
    // frame); outside one an insert never stops, it times out with a `!!` error.
    if (stop.step != cfs::BoxStepName::Pull || job_holds_machine(last_lifecycle_)) {
        spdlog::info("{} box command stopped at its {} step", backend_log_tag(),
                     stop.step == cfs::BoxStepName::Pull ? "pull" : "insert");
        return;
    }
    // _stop_for_user outside a print: the External filament is released, and
    // selecting the slot again carries on once the user has pulled it out.
    const std::string label =
        stop.target >= 0 ? helix::ui::lane_label(lane_noun(), stop.target) : std::string{};
    std::string text =
        label.empty()
            ? std::string(
                  lv_tr("Pull the External filament out by hand, then load the slot again."))
            : fmt::format(fmt::runtime(
                              lv_tr("Pull the External filament out by hand, then load {} again.")),
                          label);
    spdlog::info("{} box change stopped for the user: {}", backend_log_tag(), text);
    user_stop_text_ = text;
    helix::Notice notice{helix::NoticeSeverity::WARNING, std::move(text), 10000};
    notice.keep_in_history = true;
    lifetime_.token().defer("AmsBackendCfs::user_stop_notice",
                            [notice]() { helix::publish_notice(notice); });
}

bool AmsBackendCfs::keeps_optimistic_slot_locked() const {
    // A box that reports its command also says when nothing is loaded. Only a load this app sent
    // keeps its slot, which the box does not name yet.
    if (box_operation_running_locked()) {
        return job_.running() && (box_operation_->kind == cfs::BoxOperationKind::Load ||
                                  box_operation_->kind == cfs::BoxOperationKind::Resume);
    }
    return system_info_.action == AmsAction::LOADING;
}

void AmsBackendCfs::drop_box_operation_locked() {
    box_operation_reported_.store(false, std::memory_order_relaxed);
    if (box_operation_) {
        ++box_operation_revision_;
    }
    box_operation_.reset();
    system_info_.operation_phase = -1;
    box_fault_.reset();
    acknowledged_box_fault_.reset();
    box_user_step_.reset();
    user_stop_text_.clear();
    if (!phase_fault_stands_locked()) {
        job_.clear_failure();
    }
    report_box_locked();
}

void AmsBackendCfs::on_filament_transition_locked(bool new_detected) {
    if (!job_.running()) {
        retire_resolved_phase_fault_locked(new_detected);
        spdlog::debug("[AMS CFS] Phase: filament {} -> {} (no active op)", last_filament_detected_,
                      new_detected);
        return;
    }
    if (last_filament_detected_ && !new_detected) {
        phase_tracker_.seen_filament_drop = true;
        spdlog::info("[AMS CFS] Phase: filament drop (cut completed)");
    } else if (!last_filament_detected_ && new_detected && phase_tracker_.seen_filament_drop) {
        phase_tracker_.seen_filament_rise = true;
        spdlog::info("[AMS CFS] Phase: filament rise after drop (swap feed complete)");
    } else if (!last_filament_detected_ && new_detected && !phase_tracker_.started_with_filament) {
        // Fresh-load case: filament arrives without a prior drop. Treat the
        // rise as the start of the post-feed phase.
        phase_tracker_.seen_filament_rise = true;
        spdlog::info("[AMS CFS] Phase: filament rise (fresh feed complete)");
    }
    // Promote a pending purge target (latched earlier when the target rose
    // before feed completed) once the rise actually happens.
    if (phase_tracker_.seen_filament_rise && phase_tracker_.pending_purge_target &&
        !phase_tracker_.seen_purge_signal) {
        phase_tracker_.seen_purge_signal = true;
        spdlog::info("[AMS CFS] Phase: purge promoted (pending target jump + feed complete)");
    }
    report_phase_locked();
}

void AmsBackendCfs::on_extruder_temp_change_locked(int new_temp_deci, int new_target_deci) {
    if (!job_.running())
        return;

    if (new_target_deci > 0 && new_temp_deci >= (new_target_deci - 50 /* 5°C deci */)) {
        if (!phase_tracker_.reached_target_once) {
            phase_tracker_.reached_target_once = true;
            phase_tracker_.baseline_target_deci = new_target_deci;
            spdlog::debug("[AMS CFS] Phase: reached target {}°C, baseline latched",
                          helix::temperature_rules::deci_to_degrees(new_target_deci));
        }
    }

    // More than 10 degrees above where heating ended. The K2 macro also raises the target early,
    // before the cut, so the jump counts only once new filament has arrived.
    if (phase_tracker_.reached_target_once && phase_tracker_.baseline_target_deci > 0 &&
        new_target_deci > phase_tracker_.baseline_target_deci + 100 /* 10°C deci */ &&
        !phase_tracker_.pending_purge_target) {
        phase_tracker_.pending_purge_target = true;
        spdlog::debug(
            "[AMS CFS] Phase: purge target jump latched (target {}°C > baseline {}°C + 10)",
            helix::temperature_rules::deci_to_degrees(new_target_deci),
            helix::temperature_rules::deci_to_degrees(phase_tracker_.baseline_target_deci));
    }
    if (phase_tracker_.pending_purge_target && phase_tracker_.seen_filament_rise &&
        !phase_tracker_.seen_purge_signal) {
        phase_tracker_.seen_purge_signal = true;
        spdlog::info("[AMS CFS] Phase: purge promoted (target jump + feed complete)");
    }

    report_phase_locked();
}

void AmsBackendCfs::report_phase_locked() {
    // A box that reports its own steps is the one source of the phase.
    if (!job_.running() || box_operation_running_locked()) {
        return;
    }
    AmsAction phase;
    if (phase_tracker_.seen_purge_signal) {
        phase = AmsAction::PURGING;
    } else if (phase_tracker_.started_with_filament && !phase_tracker_.seen_filament_drop) {
        // A swap or an unload, before the cutter trips.
        phase = AmsAction::CUTTING;
    } else if ((phase_tracker_.seen_filament_drop && !phase_tracker_.seen_filament_rise) ||
               phase_tracker_.intent == AmsAction::UNLOADING) {
        // An unload feeds nothing, so it stays one even when the filament started short of the
        // toolhead switch and never crosses it.
        phase = AmsAction::UNLOADING;
    } else {
        phase = AmsAction::LOADING;
    }
    if (job_.reported() != phase) {
        spdlog::info("[AMS CFS] Phase: {} -> {}", ams_action_to_string(job_.reported()),
                     ams_action_to_string(phase));
    }
    report_action_locked(phase);
}

AmsBackendCfs::PhaseVerdict AmsBackendCfs::verify_phase_outcome(AmsAction op, bool sensor_ever_read,
                                                                bool filament_at_end,
                                                                bool bypass_unload) {
    // Only a load and an unload promise anything about the nozzle.
    if (op != AmsAction::LOADING && op != AmsAction::UNLOADING) {
        return PhaseVerdict::Ok;
    }

    if (!sensor_ever_read) {
        return PhaseVerdict::Unverifiable;
    }

    if (op == AmsAction::LOADING && !filament_at_end) {
        return PhaseVerdict::LoadDidNotReachNozzle;
    }
    if (op == AmsAction::UNLOADING && filament_at_end) {
        // Filament is still at the switch by design; the manual-pull prompt ends the operation.
        if (bypass_unload) {
            return PhaseVerdict::Ok;
        }
        return PhaseVerdict::UnloadLeftFilament;
    }
    return PhaseVerdict::Ok;
}

std::string AmsBackendCfs::phase_verdict_message(PhaseVerdict verdict, bool spool_used_up) {
    switch (verdict) {
    case PhaseVerdict::LoadDidNotReachNozzle:
        // Name the observation (nothing at the nozzle) and the likely causes,
        // because the box reports nothing useful when it gives up this way.
        return TR_NOOP("The filament did not reach the nozzle. The CFS reported no error, but "
                       "the toolhead sensor still sees no filament. Check that the spool is "
                       "seated and the path is clear, then try again.");
    case PhaseVerdict::UnloadLeftFilament:
        // The box cannot pull back a tail that has left it. Two catalog keys, so
        // refresh_translated_texts() can word it again.
        if (spool_used_up) {
            return std::string(lv_tr("This spool ran out, so the CFS cannot pull the leftover "
                                     "filament back.")) +
                   " " +
                   lv_tr("Remove the leftover filament from the toolhead by hand before "
                         "loading another spool.");
        }
        return TR_NOOP("Filament is still at the nozzle after unloading. The cut or retract may "
                       "not have completed. Clear the toolhead before loading another spool.");
    case PhaseVerdict::Ok:
    case PhaseVerdict::Unverifiable:
        break;
    }
    return {};
}

bool AmsBackendCfs::phase_fault_resolved(PhaseVerdict verdict, bool filament_detected) {
    switch (verdict) {
    case PhaseVerdict::UnloadLeftFilament:
        return !filament_detected;
    case PhaseVerdict::LoadDidNotReachNozzle:
        return filament_detected;
    case PhaseVerdict::Ok:
    case PhaseVerdict::Unverifiable:
        break;
    }
    return false;
}

bool AmsBackendCfs::phase_fault_stands_locked() const {
    return phase_fault_ != PhaseVerdict::Ok && job_.failure() == phase_fault_text_;
}

void AmsBackendCfs::retire_resolved_phase_fault_locked(bool filament_detected) {
    if (!phase_fault_stands_locked() || !phase_fault_resolved(phase_fault_, filament_detected)) {
        return;
    }
    spdlog::info("{} Toolhead sensor now reads {} - phase fault resolved, ERROR -> IDLE",
                 backend_log_tag(), filament_detected ? "filament" : "empty");
    clear_failure_locked();
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
