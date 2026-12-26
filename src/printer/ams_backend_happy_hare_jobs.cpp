// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// AmsBackendHappyHare: filament operations, recovery and gate commands.

#include "ams_backend_happy_hare.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix {

namespace {

/// The two printer.mmu filament_pos values Happy Hare's own check_if_loaded()
/// treats as "not loaded" (mmu.py FILAMENT_POS_UNKNOWN / FILAMENT_POS_UNLOADED).
/// Every other position, including the intermediate ones, is refused.
constexpr int kHappyHarePosUnknown = -1;
constexpr int kHappyHarePosUnloaded = 0;

} // namespace

AmsError AmsBackendHappyHare::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    switch (want.kind) {
    case JobKind::Load: {
        const auto* entry = slots_.get(want.target);
        if (entry && entry->info.status == SlotStatus::EMPTY) {
            return AmsErrorHelper::slot_not_available(lane_noun(), want.target);
        }
        auto load = load_command_locked(want.target);
        if (!load) {
            return gate_feeds_no_tool(want.target);
        }
        plan.gcode = std::move(*load);
        plan.action = AmsAction::LOADING;
        plan.target_slot = want.target;
        break;
    }
    case JobKind::Unload:
        if (!system_info_.filament_loaded) {
            return AmsErrorHelper::not_loaded();
        }
        plan.gcode = "MMU_UNLOAD";
        plan.action = AmsAction::UNLOADING;
        break;
    case JobKind::Eject:
        // Happy Hare decides whether to eject from the position it read before the unload this
        // starts with, so without FORCE=1 the loaded gate is only unloaded.
        plan.gcode = fmt::format("MMU_EJECT GATE={} FORCE=1", want.target);
        plan.action = AmsAction::UNLOADING;
        break;
    case JobKind::ChangeTool: {
        const std::vector<int>& ttg = system_info_.tool_to_slot_map;
        if (want.target < 0 || want.target >= static_cast<int>(ttg.size())) {
            return AmsErrorHelper::tool_out_of_range(want.target);
        }
        // HEAD_LABEL_OK: Happy Hare's T<n> is its lane change, not a head choice
        plan.gcode = fmt::format("T{}", want.target);
        plan.action = AmsAction::LOADING;
        plan.target_slot = ttg[static_cast<size_t>(want.target)];
        break;
    }
    case JobKind::Select:
        plan.gcode = fmt::format("MMU_SELECT GATE={}", want.target);
        return AmsErrorHelper::success();
    case JobKind::Cancel:
        plan.gcode = "MMU_PAUSE";
        return AmsErrorHelper::success();
    case JobKind::Recover:
        plan.gcode = "MMU_RECOVER";
        return AmsErrorHelper::success();
    case JobKind::Reset:
        plan.gcode = "MMU_HOME" + unit_suffix_locked(kAllUnits);
        plan.needs_idle = true;
        return AmsErrorHelper::success();
    case JobKind::BypassOn:
        return plan_bypass_locked(plan);
    case JobKind::BypassOff:
        if (system_info_.current_slot != -2) {
            return AmsError(AmsResult::WRONG_STATE, "Bypass not active",
                            lv_tr("Bypass mode is not currently active"), "");
        }
        plan.gcode = "MMU_HOME" + unit_suffix_locked(kAllUnits); // homing leaves the bypass
        return AmsErrorHelper::success();
    default:
        return not_offered(want);
    }
    // Each of these heats the nozzle itself and parks the toolhead.
    plan.firmware_phases = true;
    plan.home_first = true;
    plan.heats_nozzle = true;
    return AmsErrorHelper::success();
}

AmsError AmsBackendHappyHare::plan_bypass_locked(JobPlan& plan) const {
    plan.needs_idle = true;
    if (!helix::bypass_available_for(system_info_)) {
        return AmsError(AmsResult::WRONG_STATE, "Bypass not supported",
                        lv_tr("This Happy Hare system does not support bypass mode"), "");
    }
    // MMU_SELECT_BYPASS refuses at every filament position but these two, and says so only on
    // the console. filament_loaded is not the test: it is set by "Loaded" alone, not by a
    // position in between.
    if (filament_pos_ != kHappyHarePosUnloaded && filament_pos_ != kHappyHarePosUnknown) {
        return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                        lv_tr("Filament is still loaded. Unload it before enabling bypass."), "");
    }
    plan.gcode = "MMU_SELECT_BYPASS";
    return AmsErrorHelper::success();
}

void AmsBackendHappyHare::on_job_started_locked(const JobRequest& want, const JobPlan& plan) {
    job_kind_ = want.kind;
    job_phase_ = plan.action;
    job_moved_ = false;
}

JobVerdict AmsBackendHappyHare::judge_job_locked(const JobPlan& plan, JobOutcome outcome) {
    // Happy Hare answers a load, an unload or a T<n> only when it is over, and answers ok to one
    // it ignores (paused, disabled, bypass selected) or finds done already, so one it ran has
    // shown an action by then.
    if (plan.action == AmsAction::IDLE || outcome != JobOutcome::Ran || job_moved_) {
        return {};
    }
    const bool done_already = job_kind_ == JobKind::Unload
                                  ? !system_info_.filament_loaded
                                  : plan.target_slot >= 0 && system_info_.filament_loaded &&
                                        system_info_.current_slot == plan.target_slot;
    if (done_already) {
        return {};
    }
    spdlog::warn("[AMS HappyHare] '{}' answered ok but never started", plan.gcode);
    return {JobVerdict::Kind::Ignored,
            lv_tr("The filament system didn't start the operation. Check the console.")};
}

std::optional<std::string> AmsBackendHappyHare::load_command_locked(int gate) const {
    // MMU_LOAD loads the gate the selector is on and reads no GATE parameter.
    // Any other gate loads through a tool change to a tool mapped to it, which
    // selects that gate first: Happy Hare's own route from a gate to a load.
    if (system_info_.current_slot == gate) {
        return std::string("MMU_LOAD");
    }
    const auto& ttg = system_info_.tool_to_slot_map;
    const int tool_count = static_cast<int>(ttg.size());
    const int current_tool = system_info_.current_tool;
    std::optional<int> tool;
    if (current_tool >= 0 && current_tool < tool_count && ttg[current_tool] == gate) {
        tool = current_tool;
    }
    for (int t = 0; !tool && t < tool_count; ++t) {
        if (ttg[t] == gate) {
            tool = t;
        }
    }
    if (!tool) {
        return std::nullopt;
    }
    // HEAD_LABEL_OK: Happy Hare's T<n> is its lane change, not a head choice
    return fmt::format("T{}", *tool);
}

AmsError AmsBackendHappyHare::gate_feeds_no_tool(int gate) const {
    return AmsError(AmsResult::WRONG_STATE,
                    fmt::format("No tool maps to gate {} and the selector is elsewhere", gate),
                    lv_tr("This slot feeds no tool"), "", gate);
}

AmsError AmsBackendHappyHare::can_load_lane(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot_index < 0 || load_command_locked(slot_index)) {
        return AmsErrorHelper::success();
    }
    return gate_feeds_no_tool(slot_index);
}

// MMU_RECOVER re-syncs Happy Hare's idea of gate state. It moves no filament, so
// it is a fault clear rather than a position recovery.
AmsError AmsBackendHappyHare::clear_fault(int slot_index) {
    // Without GATE= MMU_RECOVER re-syncs the whole selector.
    const bool all_gates = (slot_index < 0);

    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        if (!all_gates) {
            AmsError slot_err = validate_slot_index_locked(slot_index);
            if (!slot_err) {
                return slot_err;
            }
        }
    }

    (void)AmsEngineBackend::clear_fault(slot_index);
    if (all_gates) {
        spdlog::info("[AMS HappyHare] Recovering all gates");
        return execute_gcode("MMU_RECOVER");
    }

    // MMU_RECOVER with GATE parameter recovers a specific gate's state
    spdlog::info("[AMS HappyHare] Recovering gate {}", slot_index);
    return execute_gcode("MMU_RECOVER GATE=" + std::to_string(slot_index));
}

std::string AmsBackendHappyHare::build_recover_command(const RecoverStateRequest& request) {
    std::string cmd = "MMU_RECOVER";
    if (request.bypass) {
        cmd += " BYPASS=1";
    } else if (request.slot >= 0) {
        cmd += " GATE=" + std::to_string(request.slot);
    }
    if (request.loaded.has_value()) {
        cmd += *request.loaded ? " LOADED=1" : " LOADED=0";
    }
    return cmd;
}

// State-only like clear_fault(): MMU_RECOVER moves nothing, so it is allowed
// while busy or printing, which is when a confused MMU needs correcting.
AmsError AmsBackendHappyHare::recover_with_state(const RecoverStateRequest& request) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }
        if (request.bypass) {
            if (!system_info_.supports_bypass) {
                return AmsErrorHelper::not_supported("Bypass");
            }
        } else if (request.slot >= 0) {
            AmsError slot_err = validate_slot_index_locked(request.slot);
            if (!slot_err) {
                return slot_err;
            }
        }
    }

    const std::string cmd = build_recover_command(request);
    spdlog::info("[AMS HappyHare] Recovering with asserted state: {}", cmd);
    return execute_gcode(cmd);
}

AmsError AmsBackendHappyHare::preload_lane(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        // Happy Hare's MMU_PRELOAD refuses while printing, so ours does too.
        AmsError precondition = check_preconditions(/*requires_toolhead_motion=*/true);
        if (!precondition) {
            return precondition;
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    spdlog::info("[AMS HappyHare] Preloading gate {}", slot_index);
    return execute_gcode("MMU_PRELOAD GATE=" + std::to_string(slot_index));
}

bool AmsBackendHappyHare::gate_marked_empty(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot_index >= 0 && slot_index < static_cast<int>(gate_status_raw_.size()) &&
           slots_.is_valid_index(slot_index) && gate_status_raw_[slot_index] == 0;
}

std::string AmsBackendHappyHare::mark_available_command(int gate) {
    return fmt::format("MMU_GATE_MAP GATE={} AVAILABLE=1 TEMP=0 QUIET=1", gate);
}

// Bookkeeping like MMU_RECOVER, but it asserts filament the user can see and
// Happy Hare cannot, so it waits for a running print to pause. Spoolman pull
// mode still takes it: gate status stays local there.
AmsError AmsBackendHappyHare::mark_gate_available(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }
        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
        AmsError printing = refuse_if_printing();
        if (!printing) {
            return printing;
        }
    }

    spdlog::info("[AMS HappyHare] Marking gate {} available", slot_index);
    return execute_gcode(mark_available_command(slot_index));
}

std::string AmsBackendHappyHare::eject_unavailable_reason(int slot_index) const {
    if (get_slot_info(slot_index).status != SlotStatus::UNKNOWN) {
        return {};
    }
    return lv_tr("Run Check Slot to see if this gate holds filament");
}

AmsError AmsBackendHappyHare::eject_lane(int slot_index) {
    bool unloads_first = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        unloads_first = system_info_.filament_loaded && system_info_.current_slot == slot_index;
        // Ejecting the loaded gate unloads the toolhead first, so a print
        // refuses it as it refuses Unload.
        AmsError precondition = check_preconditions(/*requires_toolhead_motion=*/unloads_first);
        if (!precondition) {
            return precondition;
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    spdlog::info("[AMS HappyHare] Ejecting gate {}{}", slot_index,
                 unloads_first ? " (unloading first)" : "");
    if (unloads_first) {
        return run_eject(slot_index);
    }
    return execute_gcode("MMU_EJECT GATE=" + std::to_string(slot_index));
}

AmsError AmsBackendHappyHare::select_gate(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    spdlog::info("[AMS HappyHare] Selecting gate {} (no load)", slot_index);
    return execute_gcode("MMU_SELECT GATE=" + std::to_string(slot_index));
}

AmsError AmsBackendHappyHare::move_selector(int delta) {
    int target = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        const int count = slots_.slot_count();
        if (count <= 0) {
            return AmsErrorHelper::not_supported("Selector jog");
        }

        // Read the underlying member directly: get_current_slot() locks mutex_.
        int base = system_info_.current_slot;
        if (base < 0) {
            base = 0; // No current / bypass (-1, -2) -> treat as gate 0.
        }
        target = std::clamp(base + delta, 0, count - 1);
    }

    spdlog::info("[AMS HappyHare] Jog selector by {} -> gate {}", delta, target);
    return execute_gcode("MMU_SELECT GATE=" + std::to_string(target));
}

AmsError AmsBackendHappyHare::check_gate(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }

        AmsError slot_err = validate_slot_index_locked(slot_index);
        if (!slot_err) {
            return slot_err;
        }
    }

    spdlog::info("[AMS HappyHare] Checking gate {}", slot_index);
    return execute_gcode("MMU_CHECK_GATE GATE=" + std::to_string(slot_index));
}

AmsError AmsBackendHappyHare::check_all_gates() {
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (!running_) {
            return AmsErrorHelper::not_connected("Happy Hare backend not started");
        }
    }

    spdlog::info("[AMS HappyHare] Checking all gates");
    return execute_gcode("MMU_CHECK_GATE");
}

AmsError AmsBackendHappyHare::do_cancel() {
    bool failed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_ && system_info_.action == AmsAction::IDLE) {
            return AmsErrorHelper::success(); // Nothing to cancel
        }
        failed = system_info_.action == AmsAction::ERROR && !job_.stuck();
    }
    // Nothing runs behind the error an operation ended in, and MMU_PAUSE would raise a pause.
    return failed ? AmsEngineBackend::clear_fault(-1) : AmsEngineBackend::do_cancel();
}

} // namespace helix
