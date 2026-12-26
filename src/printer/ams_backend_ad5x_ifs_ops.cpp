// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_ad5x_ifs_internal.h"
#include "ams_fault_event.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/run_after.h"
#include "core/temperature_units.h"
#include "error_wording.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "max_flow.h"
#include "post_op_cooldown_manager.h"
#include "print_lifecycle_state.h"
#include "printer_calibration_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "temperature_rules.h"
#include "toolhead_homing.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <array>
#include <functional>
#include <lvgl.h>

namespace helix {

using json = nlohmann::json;

using ams_backend_ad5x_ifs_detail::kZmodChangeIdleChannel;
using ams_backend_ad5x_ifs_detail::kZmodChangeMacro;
using ams_backend_ad5x_ifs_detail::zmod_change_channel;

namespace {

/// Names only the temperatures that are known.
std::string heating_detail(int target_deci, int current_deci) {
    const auto shown = [](int deci) {
        return units::format_display_temp(helix::temperature_rules::deci_to_degrees(deci));
    };
    if (target_deci > 0 && current_deci > 0) {
        return fmt::format(fmt::runtime(lv_tr("Heating nozzle to {} ({})")), shown(target_deci),
                           shown(current_deci));
    }
    if (target_deci > 0) {
        return fmt::format(fmt::runtime(lv_tr("Heating nozzle to {}")), shown(target_deci));
    }
    if (current_deci > 0) {
        return fmt::format(fmt::runtime(lv_tr("Heating nozzle ({})")), shown(current_deci));
    }
    return lv_tr("Heating nozzle");
}

/// The print lifecycle, or Idle before PrinterState's subjects exist.
[[nodiscard]] PrintState current_print_lifecycle() {
    if (!get_printer_state().are_subjects_initialized()) {
        return PrintState::Idle;
    }
    return get_printer_state().print_state().get_print_lifecycle();
}

/// homed_axes holds x, y and z. Not homed before PrinterState's subjects exist,
/// which keeps every homing-gated offer withdrawn rather than guessing.
[[nodiscard]] bool toolhead_homed_now() {
    return get_printer_state().are_subjects_initialized() && toolhead_is_homed(get_printer_state());
}

[[nodiscard]] bool job_holds_machine_now() {
    return get_printer_state().are_subjects_initialized() &&
           job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
}

/// Klipper's idle_timeout reads "Printing": some G-code is executing.
[[nodiscard]] bool klipper_busy_now() {
    return get_printer_state().are_subjects_initialized() &&
           lv_subject_get_int(
               get_printer_state().calibration_state().get_idle_timeout_printing_subject()) == 1;
}

/// 50 mm at 10 mm/s, like filament_purge_fallback_gcode(). A bare `G1 E` needs no homing, which
/// mid-job would probe down into the part.
constexpr int kRunoutPurgeMm = 50;
constexpr int kRunoutPurgeFeedrateMmMin = 10 * 60;

} // namespace

namespace ams_backend_ad5x_ifs_detail {

[[nodiscard]] std::optional<int> zmod_change_channel(const nlohmann::json& status) {
    auto* it = helix::json_util::find_object(status, kZmodChangeMacro);
    if (it == nullptr) {
        return std::nullopt;
    }
    auto* data = helix::json_util::find_object(*it, "last_data");
    if (data == nullptr) {
        return std::nullopt;
    }
    const auto channel = helix::json_util::read_integer_field(*data, "channel");
    if (!channel) {
        return std::nullopt;
    }
    return *channel;
}

} // namespace ams_backend_ad5x_ifs_detail

namespace {

/// What each step shows, by its index.
constexpr std::array kIfsUnloadPhases{AmsAction::HEATING, AmsAction::CUTTING, AmsAction::UNLOADING};
constexpr std::array kIfsLoadPhases{AmsAction::HEATING, AmsAction::LOADING, AmsAction::PURGING};

/// How far below its target, in tenths of a degree, the nozzle counts as heated.
constexpr int kAtTargetDeci = 5;

/// A phase's status line past the heating, as its catalog key.
const char* phase_detail(AmsAction action) {
    switch (action) {
    case AmsAction::CUTTING:
        return TR_NOOP("Cutting filament");
    case AmsAction::UNLOADING:
        return TR_NOOP("Retracting filament from nozzle");
    case AmsAction::LOADING:
        return TR_NOOP("Feeding filament to nozzle");
    default:
        return TR_NOOP("Purging old filament");
    }
}

} // namespace

AmsBackendAd5xIfs::BinPurgeMacros
AmsBackendAd5xIfs::bin_purge_macros(const helix::PrinterDiscovery& hw) {
    BinPurgeMacros macros;
    macros.home_if_needed = hw.has_macro("_G28");
    macros.goto_bin = hw.has_macro("_GOTO_TRASH");
    macros.stock_purge = hw.has_macro("PURGE_FILAMENT");
    return macros;
}

std::string AmsBackendAd5xIfs::bin_purge_preamble(const BinPurgeMacros& macros,
                                                  bool job_holds_machine) {
    if (!macros.bin_route()) {
        return {};
    }
    // A job holding the machine has homed already, and homing then would probe down into the part.
    return job_holds_machine ? "_GOTO_TRASH" : "_G28\n_GOTO_TRASH";
}

std::string AmsBackendAd5xIfs::runout_purge_gcode(const BinPurgeMacros& macros,
                                                  float max_flow_mm3_s,
                                                  float filament_diameter_mm) {
    if (macros.bin_route() && macros.stock_purge) {
        return bin_purge_preamble(macros, /*job_holds_machine=*/true) + "\nPURGE_FILAMENT";
    }
    return "M83\nG1 E" + std::to_string(kRunoutPurgeMm) + " F" +
           std::to_string(helix::max_flow::hold_feed_rate_mm_min(
               kRunoutPurgeFeedrateMmMin, max_flow_mm3_s, filament_diameter_mm));
}

AmsError AmsBackendAd5xIfs::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    const bool module = ifs_module_live_.load();
    // Z-Mod's own change is moving filament that IFS_UNLOCK would let go of.
    const auto change_holds_filament = [] {
        return AmsErrorHelper::busy("a Z-Mod filament change");
    };
    switch (want.kind) {
    case JobKind::Load: {
        // Each load macro first takes out whatever lane is seated, then heats, feeds and purges.
        const std::string port = std::to_string(want.target + 1);
        plan.gcode = (module ? "IFS_LOAD SLOT=" : "INSERT_PRUTOK_IFS PRUTOK=") + port;
        plan.target_slot = want.target;
        plan.ends_nozzle_off = !module;
        break;
    }
    case JobKind::ChangeTool: {
        if (want.target < 0 || want.target >= kToolMapSize) {
            return AmsErrorHelper::tool_out_of_range(want.target);
        }
        const int port = tool_map_[static_cast<size_t>(want.target)];
        if (!valid_port(port)) {
            return AmsErrorHelper::invalid_parameter("Tool " + helix::ui::tool_label(want.target) +
                                                     " is not mapped to any port");
        }
        // HEAD_LABEL_OK: the IFS module's own T<n> is its lane change into its one nozzle
        plan.gcode = module ? "T" + std::to_string(want.target)
                            : "A_CHANGE_FILAMENT CHANNEL=" + std::to_string(port);
        plan.target_slot = port - 1;
        break;
    }
    case JobKind::Unload:
        return plan_unload_locked(want.target, plan);
    case JobKind::Select:
        // On the module selecting a slot loads it.
        if (module) {
            return AmsError(AmsResult::NOT_SUPPORTED,
                            "select_slot: the standalone IFS module has no load-free selection",
                            lv_tr("This firmware can only switch slots by loading them"));
        }
        plan.gcode = "SET_EXTRUDER_SLOT SLOT=" + std::to_string(want.target + 1);
        return AmsErrorHelper::success();
    case JobKind::Cancel:
        if (reported_action_ == AmsAction::SELECTING) {
            return change_holds_filament();
        }
        // Sent with the IFS offline too: Klipper gives up on it after about 25 s.
        plan.gcode = module ? "IFS_STOP" : "IFS_UNLOCK";
        plan.frees_screen = true;
        return AmsErrorHelper::success();
    case JobKind::Recover:
    case JobKind::Reset:
        if (reported_action_ == AmsAction::SELECTING) {
            return change_holds_filament();
        }
        // The firmware's hard reset (F15) has no safe macro, so both send the same.
        plan.gcode = module ? "IFS_RESET_DRIVER" : "IFS_UNLOCK";
        plan.needs_idle = want.kind == JobKind::Reset;
        return link_refusal();
    case JobKind::BypassOn:
    case JobKind::BypassOff:
        return plan_bypass_locked(want.kind == JobKind::BypassOn, plan);
    case JobKind::LoadMeasured:
    case JobKind::LoadBatch:
    case JobKind::UnloadBatch:
    case JobKind::Eject:
    case JobKind::Park:
        return not_offered(want);
    }
    plan.action = AmsAction::HEATING;
    plan.firmware_phases = true;
    // Whether FlashForge's A_CHANGE_FILAMENT homes is unknown. The others home only an unhomed
    // toolhead, so homing first never homes twice.
    plan.home_first = true;
    plan.nozzle_done = true;
    return AmsErrorHelper::success();
}

AmsBackendAd5xIfs::UnloadRoute AmsBackendAd5xIfs::unload_route_locked(int slot_index) const {
    using To = UnloadRoute::To;
    const auto refused = [](const char* technical, std::string user) {
        return UnloadRoute{To::Refused, -1, AmsError(AmsResult::WRONG_STATE, technical, user)};
    };
    const bool clear_toolhead = slot_index == kClearToolheadSlot;
    const int current_slot = system_info_.current_slot;
    const int seated_slot = seated_chan_ > 0 ? seated_chan_ - 1 : -1;

    // The toolhead unload backs out whatever is at the nozzle, whichever slot was tapped. A lane
    // that is neither active nor seated is retracted cold instead; the seated channel counts on
    // its own, since a plugin's active slot can name another lane and a cold retract of the
    // seated one would grind it (#981).
    if (slot_index >= 0 && slot_index != current_slot && slot_index != seated_slot &&
        (current_slot >= 0 || seated_slot >= 0)) {
        return {To::Lane, slot_index};
    }

    if (head_empty_for_unload_routing_locked()) {
        // The firmware's toolhead unload homes and then does nothing here.
        const int lane = clear_toolhead     ? -1
                         : slot_index >= 0  ? slot_index
                         : seated_slot >= 0 ? seated_slot
                                            : current_slot;
        if (lane < 0) {
            return refused("unload_filament: head sensor empty, no seated or active lane",
                           lv_tr("Nothing to unload: no filament at the nozzle"));
        }
        return {To::Lane, lane};
    }
    if (clear_toolhead) {
        return {To::ClearToolhead};
    }

    int lane = slot_index;
    if (slot_index < 0 && current_slot < 0) {
        // What only the user can answer is refused before anything heats, and the caller asks
        // (unload_lane_question()).
        const UnloadLaneDecision decision = unload_lane_decision_locked();
        switch (decision.verdict) {
        case UnloadLaneVerdict::UnloadLane:
            lane = decision.lane;
            break;
        case UnloadLaneVerdict::ConfirmClear:
            return refused("unload_filament: only an extruder clear is possible, unconfirmed",
                           lv_tr("Confirm clearing the extruder to unload it"));
        case UnloadLaneVerdict::ConfirmLane:
        case UnloadLaneVerdict::PickLane:
            return refused("unload_filament: no lane names the filament in the toolhead",
                           lv_tr("Choose which lane is in the toolhead to unload it"));
        case UnloadLaneVerdict::NotToolhead:
            break;
        }
    }
    if (ifs_module_live_.load()) {
        // Always named: bare, IFS_UNLOAD falls back on records that can disagree with the slot
        // shown here.
        return {To::Toolhead, lane < 0 ? current_slot : lane};
    }

    // Native Z-Mod unloads the lane in FFMInfo.channel. With no active slot only the file says
    // what that holds: our copy of it is zeroed on an eject.
    if (lane < 0 || current_slot >= 0) {
        return {To::Toolhead, lane};
    }
    switch (native_lane_dispatch(lane, ffm_file_read_, ffm_file_channel_)) {
    case NativeLaneDispatch::AsRecorded:
        break;
    case NativeLaneDispatch::Declare: {
        UnloadRoute route{To::Toolhead, lane};
        route.declare_lane = true;
        return route;
    }
    case NativeLaneDispatch::RecordUnread: {
        UnloadRoute route =
            refused("unload_filament: FFMInfo.channel not read yet",
                    lv_tr("Still reading the printer's lane record. Try again in a moment."));
        route.record_unread = true;
        return route;
    }
    case NativeLaneDispatch::NoRecord:
        return refused("unload_filament: Adventurer5M.json has no FFMInfo.channel",
                       no_lane_record_message());
    case NativeLaneDispatch::RecordNamesOther:
        return refused("unload_filament: FFMInfo.channel names another lane",
                       fmt::format(fmt::runtime(lv_tr("The printer records lane {} in the "
                                                      "toolhead, not this one")),
                                   ffm_file_channel_.value_or(0)));
    }
    return {To::Toolhead, lane};
}

AmsError AmsBackendAd5xIfs::plan_unload_locked(int slot_index, JobPlan& plan) const {
    const UnloadRoute route = unload_route_locked(slot_index);
    const bool module = ifs_module_live_.load();
    switch (route.to) {
    case UnloadRoute::To::Refused:
        return route.refusal;
    case UnloadRoute::To::Lane: // do_unload_filament() ejects it
        return AmsErrorHelper::wrong_state("lane not at the toolhead", "a lane eject");
    case UnloadRoute::To::ClearToolhead:
        plan.gcode = clear_toolhead_gcode(module, last_extruder_target_deci_);
        break;
    case UnloadRoute::To::Toolhead: {
        const int port = route.lane + 1; // DISPLAY_NUMBERING_OK: 1-based SLOT= gcode parameter
        const std::string slot = " SLOT=" + std::to_string(port);
        if (module) {
            plan.gcode = route.lane >= 0 ? "IFS_UNLOAD" + slot : "IFS_UNLOAD";
        } else {
            // Z-Mod's own "Remove from extruder": it homes, drops the stub in the trash and turns
            // the nozzle off, which the bare IFS_REMOVE_CURRENT_PRUTOK does not. With 0 in
            // FFMInfo.channel it does nothing, so the lane is declared first; that only writes
            // the record.
            plan.gcode = route.declare_lane ? "SET_EXTRUDER_SLOT" + slot + "\n" : "";
            plan.gcode += "_IFS_REMOVE_CURRENT_PRUTOK";
        }
        break;
    }
    }
    plan.action = AmsAction::HEATING;
    plan.firmware_phases = true;
    plan.nozzle_done = true;
    plan.ends_nozzle_off = !module;
    return AmsErrorHelper::success();
}

AmsError AmsBackendAd5xIfs::plan_bypass_locked(bool on, JobPlan& plan) const {
    plan.needs_idle = true;
    // The firmware reads these settings at every color change and print start.
    if (AmsError printing = refuse_if_printing(/*paused_blocks=*/true); !printing.success()) {
        return printing;
    }
    if (on && !head_empty_for_unload_routing_locked()) {
        return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                        lv_tr("Filament is still loaded. Unload it before enabling bypass."), "");
    }
    if (zmod_direct_feed_applies_locked()) {
        if (on && !zmod_feed_) {
            // Saving defaults as the user's values would restore over their own.
            return AmsErrorHelper::wrong_state("Z-Mod settings not read yet",
                                               "a save_variables frame");
        }
        plan.gcode = on ? zmod_direct_feed::enable_gcode()
                        : zmod_direct_feed::restore_gcode(direct_feed_store_->load());
    } else if (has_ifs_vars_) {
        plan.gcode = on ? "_IFS_VARS external=1" : "_IFS_VARS external=0";
    }
    // Neither: the firmware has no bypass to switch, and the mode is ours alone.
    return AmsErrorHelper::success();
}

void AmsBackendAd5xIfs::on_job_started_locked(const JobRequest& want, const JobPlan& plan) {
    note_filament_op_dispatch_locked();
    phase_tracker_ = IfsPhaseTracker{};
    phase_tracker_.is_unload = want.kind == JobKind::Unload;
    phase_tracker_.swap =
        want.kind == JobKind::ChangeTool ||
        (want.kind == JobKind::Load && seated_chan_ > 0 && seated_chan_ - 1 != want.target);
    // 0 when no frame has named one: the status line then leaves the target out.
    phase_tracker_.target_deci = std::max(0, last_extruder_target_deci_);
    last_progress_temp_deci_ = 0;
    note_phase_progress_locked();
    show_action_locked();
    spdlog::info("{} Sending: {}", backend_log_tag(), plan.gcode);
}

void AmsBackendAd5xIfs::on_unseen_job_locked(const JobRequest& want, const JobPlan& plan) {
    if (want.kind == JobKind::Cancel) {
        show_action_locked(); // no job is running now, so its phases end
        return;
    }
    if ((want.kind != JobKind::BypassOn && want.kind != JobKind::BypassOff) || plan.gcode.empty()) {
        return;
    }
    if (want.kind == JobKind::BypassOn && zmod_direct_feed_applies_locked()) {
        save_direct_feed_settings_locked();
    }
    bypass_pending_ = want.kind == JobKind::BypassOn;
    bypass_write_answered_ = false;
}

void AmsBackendAd5xIfs::on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) {
    const bool ran = outcome == JobOutcome::Ran;
    switch (kind) {
    case JobKind::Load:
    case JobKind::ChangeTool:
    case JobKind::Unload:
        if (kind == JobKind::Unload && ran) {
            clear_head_loaded_after_unload_locked();
            for (int i = 0; i < port_count(); ++i) {
                update_slot_from_state(i);
            }
        }
        show_action_locked();
        schedule_zcolor_query(kind == JobKind::Unload ? "unload_ended" : "load_ended");
        break;
    case JobKind::Cancel:
        if (ran) {
            if (reported_action_ != AmsAction::SELECTING) {
                report_firmware_locked(AmsAction::IDLE);
            }
            clear_failure_locked();
            retire_fault_locked("cancel");
        }
        break;
    case JobKind::Recover:
    case JobKind::Reset:
        if (ran) {
            retire_fault_locked("recovery");
        }
        break;
    case JobKind::BypassOn:
    case JobKind::BypassOff:
        if (plan.gcode.empty()) {
            external_mode_ = kind == JobKind::BypassOn;
        } else if (!ran) {
            bypass_pending_.reset();
        } else {
            bypass_write_answered_ = true;
            // The user's values are the firmware's again. A failed write keeps the record for the
            // next attempt.
            if (kind == JobKind::BypassOff && zmod_direct_feed_applies_locked() &&
                direct_feed_store_->load()) {
                direct_feed_store_->clear();
            }
        }
        break;
    default:
        break;
    }
}

void AmsBackendAd5xIfs::save_direct_feed_settings_locked() {
    const zmod_direct_feed::Settings current = zmod_feed_.value_or(zmod_direct_feed::Settings{});
    // Ahead of the write, so an app that dies before the next frame still leaves the user's
    // values to restore. Settings already feeding direct are not the user's, so a second enable
    // keeps the first one's record. REMOVE_FILAMENT is the exception: no direct-feed mode set
    // elsewhere changes it.
    if (!zmod_direct_feed::feeds_direct(current)) {
        direct_feed_store_->save(current);
        return;
    }
    const auto record = direct_feed_store_->load();
    if (!record || !record->remove_filament) {
        zmod_direct_feed::Settings kept = record.value_or(current);
        kept.remove_filament = current.remove_filament;
        direct_feed_store_->save(kept);
    }
}

AmsError AmsBackendAd5xIfs::do_unload_filament(int slot_index) {
    UnloadRoute route;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        note_filament_op_dispatch_locked();
        route = unload_route_locked(slot_index);
    }
    if (route.to == UnloadRoute::To::Lane) {
        return eject_lane(route.lane);
    }
    if (route.record_unread) {
        read_adventurer_json();
    }
    return AmsEngineBackend::do_unload_filament(slot_index);
}

bool AmsBackendAd5xIfs::slot_unloads_to_toolhead(int slot_index, bool /*loaded_hint*/) const {
    // The hint reads true for every lane while the firmware has lost its active slot, so the
    // route alone decides.
    std::lock_guard<std::mutex> lock(mutex_);
    return !head_empty_for_unload_routing_locked() &&
           unload_route_locked(slot_index).to != UnloadRoute::To::Lane;
}

AmsError AmsBackendAd5xIfs::eject_lane(int slot_index) {
    int len = filament_eject_default_.first;
    int speed = filament_eject_default_.second;
    std::string material;
    // Ejecting its loaded lane, the module also clears the extruder, and raises an error when it
    // can find no temperature. A lane without a material needs one named.
    std::optional<int> eject_temp_c;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (AmsError refused = ready_for_locked(Need::Idle); !refused.success()) {
            return refused;
        }

        // The action stays idle, so this stamp is all the runout check sees of it (#1250).
        note_filament_op_dispatch_locked();

        if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
            return err;
        }

        // The retract would grind the strand in the toolhead. By the rule unload_route_locked()
        // sends lanes here with, so it never refuses what that routed.
        if (system_info_.current_slot == slot_index && !head_empty_for_unload_routing_locked()) {
            return AmsError(AmsResult::WRONG_STATE, "Lane is loaded in toolhead",
                            lv_tr("Unload from toolhead first"), lv_tr("Use Unload before Eject"));
        }

        material = materials_[slot_index];
        if (!material.empty()) {
            auto it = filament_eject_params_.find(material);
            if (it != filament_eject_params_.end()) {
                len = it->second.first;
                speed = it->second.second;
            }
        }
        if (module_loaded_ == std::optional<int>(slot_index + 1) && material.empty()) {
            eject_temp_c = clear_toolhead_temp_c(last_extruder_target_deci_);
        }
    }

    int port = slot_index + 1; // DISPLAY_NUMBERING_OK: 1-based SLOT= gcode parameter (IFS_EJECT)
    const std::string port_str = std::to_string(port);
    AmsError err39;
    // A failed eject may have left the filament where it was: the port says.
    const auto finished = [this, slot_index]() { on_eject_finished(slot_index); };
    const auto failed = [finished](const MoonrakerError&) { finished(); };
    if (ifs_module_live_.load()) {
        // One command clamps, retracts and lets go.
        spdlog::info("{} Eject lane {} (port {}) -> IFS_EJECT", backend_log_tag(), slot_index,
                     port);
        err39 = execute_gcode("IFS_EJECT SLOT=" + port_str +
                                  (eject_temp_c ? " TEMP=" + std::to_string(*eject_temp_c) : ""),
                              finished, failed);
    } else {
        spdlog::info("{} Cold eject lane {} (port {}, material '{}') -> IFS_F24 / IFS_F11 LEN={} "
                     "SPEED={} / IFS_F39",
                     backend_log_tag(), slot_index, port, material, len, speed);

        // As Z-Mod's _REMOVE_PRUTOK_IFS: clamp so the gear grips, retract the whole tube cold, let
        // go so the filament can be pulled out by hand.
        AmsError err = execute_gcode("IFS_F24 PRUTOK=" + port_str);
        if (!err.success()) {
            return err;
        }
        err = execute_gcode("IFS_F11 PRUTOK=" + port_str + " LEN=" + std::to_string(len) +
                            " SPEED=" + std::to_string(speed));
        if (!err.success()) {
            return err;
        }
        err39 = execute_gcode("IFS_F39 PRUTOK=" + port_str, finished, failed);
    }
    if (err39.success()) {
        // Shown at once: the next reading waits behind the eject itself (#1065). The record stays
        // (#1071).
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (clear_seated_if_ejected_locked(slot_index)) {
                changed = true;
            }
            if (port_presence_[slot_index]) {
                port_presence_[slot_index] = false;
                eject_hold_[static_cast<size_t>(slot_index)] = EjectHold::Running;
                changed = true;
            }
            if (changed) {
                update_slot_from_state(slot_index);
            }
        }
        if (changed) {
            emit_event(EVENT_STATE_CHANGED);
        }
        schedule_zcolor_query("eject_lane");
    }
    return err39;
}

bool AmsBackendAd5xIfs::eject_holds_reading_locked(size_t idx, bool detected) {
    if (!detected) {
        eject_hold_[idx] = EjectHold::None;
    }
    return eject_hold_[idx] == EjectHold::Running;
}

void AmsBackendAd5xIfs::on_eject_finished(int slot_index) {
    auto judge = [this, token = lifetime_.token(), slot_index]() {
        token.defer("Ad5xIfsBackend::judge_ejected_port",
                    [this, slot_index]() { judge_ejected_port(slot_index); });
    };
    if (lv_is_initialized()) {
        helix::run_after_ms(kEjectSettleMs, std::move(judge));
    } else {
        judge();
    }
}

void AmsBackendAd5xIfs::judge_ejected_port(int slot_index) {
    const auto idx = static_cast<size_t>(slot_index);
    bool still_present = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (eject_hold_[idx] != EjectHold::Running) {
            return;
        }
        eject_hold_[idx] = EjectHold::Finished;
        // These sensors report changes only, so an empty reading would have ended the hold already.
        still_present = has_per_port_sensors_ || ifs_module_live_.load();
        if (still_present) {
            port_presence_[idx] = true;
            note_presence_transition_locked(slot_index, false, true);
            update_slot_from_state(slot_index);
        }
    }
    if (still_present) {
        emit_event(EVENT_STATE_CHANGED);
    } else {
        schedule_zcolor_query("eject_finished");
    }
}

void AmsBackendAd5xIfs::release_zmod_change_locked(const char* reason) {
    spdlog::warn("{} Z-Mod filament change released: {}", backend_log_tag(), reason);
    zmod_change_stale_ = true;
    report_firmware_locked(AmsAction::IDLE);
}

void AmsBackendAd5xIfs::apply_zmod_change_macro_locked(const json& status) {
    const std::optional<int> channel = zmod_change_channel(status);
    if (!channel) {
        return;
    }
    if (*channel == kZmodChangeIdleChannel) {
        zmod_change_stale_ = false;
        if (reported_action_ == AmsAction::SELECTING) {
            report_firmware_locked(AmsAction::IDLE);
        }
    } else if (!zmod_change_stale_ && system_info_.action == AmsAction::IDLE) {
        zmod_change_in_job_ = job_holds_machine_now();
        zmod_change_saw_busy_ = klipper_busy_now();
        report_firmware_locked(AmsAction::SELECTING, TR_NOOP("Changing filament"));
    }
}

void AmsBackendAd5xIfs::retire_fault_locked(const char* why) {
    if (reported_action_ == AmsAction::ERROR || job_.stuck()) {
        report_firmware_locked(AmsAction::IDLE);
    }
    clear_runout_locked(why);
}

AmsError AmsBackendAd5xIfs::clear_fault(int slot_index) {
    AmsError refused;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        refused = ready_for_locked(Need::Idle);
        if (refused.success()) {
            if (system_info_.action != AmsAction::ERROR) {
                return AmsErrorHelper::success();
            }
            // The module says driver_error once, so a fault dropped here would never come back
            // while the board stays faulted. Only IFS_RESET_DRIVER (recover()) clears it.
            if (module_driver_fault_) {
                return AmsErrorHelper::not_supported("Clearing a module driver fault");
            }
            retire_fault_locked("dismissed");
        }
    }
    // With the IFS offline nothing can be sent, but a failure of our own can still go.
    const AmsError cleared = AmsEngineBackend::clear_fault(slot_index);
    if (!refused.success()) {
        return refused;
    }
    // The module has no operation lock to release.
    return ifs_module_live_.load() ? cleared : execute_gcode("IFS_UNLOCK");
}

std::vector<helix::RecoveryAction>
AmsBackendAd5xIfs::runout_recovery_actions(const RunoutRecoveryInputs& in) {
    std::vector<helix::RecoveryAction> actions;
    const bool offer_load = !in.unit_offline && !in.head_has_filament && !in.load_gcode.empty();

    // Heats by itself. Its `_G28` homes an unhomed toolhead, so it is offered homed only and
    // checked again on the tap.
    if (offer_load) {
        helix::RecoveryAction load{lv_tr("Load"), in.load_gcode, "ifs::load", "primary"};
        load.requires_homed = true;
        actions.push_back(std::move(load));
    }

    // Resuming extrudes at once, so it needs a hot nozzle. With the head empty the firmware refuses
    // it.
    actions.push_back({lv_tr("Resume"), "RESUME", "ifs::resume",
                       in.head_has_filament ? "primary" : "", /*needs_hot_nozzle=*/true});

    actions.push_back(
        {lv_tr("Purge"), in.purge_gcode, "ifs::purge", "", /*needs_hot_nozzle=*/true});

    // IFS_UNLOCK only lets go of the lanes. The module's IFS_RESET_DRIVER resets its stepper
    // driver.
    if (!in.unit_offline) {
        const bool resets_driver = in.unlock_gcode == "IFS_RESET_DRIVER";
        actions.push_back(
            {lv_tr("Recover"), in.unlock_gcode, "ifs::unlock", resets_driver ? "danger" : ""});
    }
    return actions;
}

std::vector<helix::RecoveryAction> AmsBackendAd5xIfs::build_recovery_actions() const {
    const char* unlock_cmd = ifs_module_live_.load() ? "IFS_RESET_DRIVER" : "IFS_UNLOCK";
    if (!runout_active_) {
        // Moves no filament, so a cold nozzle is fine.
        if (!ifs_answering()) {
            return {};
        }
        return {{lv_tr("Recover"), unlock_cmd, "ifs::unlock", "primary"}};
    }

    // Offered only where a paused job may load: with the toolhead homed the macro's `_G28` does
    // nothing, else it would probe into the part.
    RunoutRecoveryInputs in;
    in.head_has_filament = head_switch_seen_ && head_switch_present_;
    float runout_limit_mm3_s = 0.0f;
    if (const SlotInfo* lane = slot_info_locked(runout_slot_)) {
        runout_limit_mm3_s = helix::max_flow::limit_for(lane->material, lane->catalog_id, 0).mm3_s;
    }
    in.purge_gcode = runout_purge_gcode(bin_purge_macros_, runout_limit_mm3_s,
                                        get_printer_state().get_discovery().filament_diameter_mm());
    in.unlock_gcode = unlock_cmd;
    in.unit_offline = !ifs_answering();
    const bool load_blocked = print_blocks_filament_load(
        current_print_lifecycle(), filament_ops_self_home(), self_home_skipped_when_homed(),
        toolhead_homed_now(), !head_empty_for_unload_routing_locked());
    if (runout_slot_ >= 0 && !load_blocked) {
        const int port = runout_slot_ + 1; // DISPLAY_NUMBERING_OK: 1-based PRUTOK= gcode parameter
        in.load_gcode = "INSERT_PRUTOK_IFS PRUTOK=" + std::to_string(port);
    }
    return runout_recovery_actions(in);
}

std::optional<helix::ErrorEvent> AmsBackendAd5xIfs::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.action != AmsAction::ERROR)
        return std::nullopt;
    if (runout_active_) {
        return helix::make_ams_fault_event(
            helix::ErrorSource::IFS, lv_tr("Filament Runout"),
            with_link_note(system_info_.operation_detail.empty()
                               ? std::string(lv_tr("Filament ran out at the toolhead"))
                               : std::string(lv_tr(system_info_.operation_detail.c_str()))),
            build_recovery_actions());
    }
    // The detail is the firmware's own words; the wording table says what they mean, as it does for
    // the console.
    if (const auto known = helix::error_wording::classify(system_info_.operation_detail,
                                                          &get_printer_state().get_discovery())) {
        if (const auto worded = helix::error_wording::word(*known)) {
            return helix::make_ams_fault_event(helix::ErrorSource::IFS, worded->summary,
                                               with_link_note(worded->detail()),
                                               build_recovery_actions());
        }
    }
    return helix::make_ams_fault_event(
        helix::ErrorSource::IFS, lv_tr("Filament System Error"),
        with_link_note(system_info_.operation_detail.empty()
                           ? std::string(lv_tr("Filament operation failed"))
                           : std::string(lv_tr(system_info_.operation_detail.c_str()))),
        build_recovery_actions());
}

std::string AmsBackendAd5xIfs::with_link_note(std::string detail) const {
    if (const AmsError link = link_refusal(); !link.success()) {
        detail += "\n\n";
        detail += link.user_msg;
    }
    return detail;
}

std::optional<bool> AmsBackendAd5xIfs::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!head_switch_seen_) {
        return std::nullopt;
    }
    return head_switch_present_ && system_info_.current_slot < 0;
}

std::optional<int> AmsBackendAd5xIfs::remembered_unload_lane_locked() const {
    if (!persisted_seated_slot_.has_value()) {
        return std::nullopt;
    }
    const int slot = *persisted_seated_slot_;
    if (!valid_slot(slot) || !port_presence_[static_cast<size_t>(slot)]) {
        return std::nullopt;
    }
    return slot;
}

AmsBackendAd5xIfs::UnloadLaneDecision
AmsBackendAd5xIfs::decide_unload_lane(const UnloadLaneInputs& in) {
    if (!in.head_loaded) {
        return {UnloadLaneVerdict::NotToolhead, -1};
    }
    if (in.recorded_lane >= 0) {
        return {UnloadLaneVerdict::UnloadLane, in.recorded_lane};
    }
    // Only one lane fits in the shared path, so the filament at the head is that lane's.
    if (in.module && in.at_hub_lane >= 0 && in.at_hub_lane < kMaxPorts &&
        in.present[static_cast<size_t>(in.at_hub_lane)]) {
        return {UnloadLaneVerdict::UnloadLane, in.at_hub_lane};
    }
    // A guess even with one lane: a runout tail, or filament fed from outside the IFS, breaks it.
    int lone = -1;
    int count = 0;
    for (int i = 0; i < kMaxPorts; ++i) {
        if (in.present[static_cast<size_t>(i)]) {
            lone = i;
            ++count;
        }
    }
    if (count == 0) {
        return {UnloadLaneVerdict::ConfirmClear, -1};
    }
    if (count == 1) {
        return {UnloadLaneVerdict::ConfirmLane, lone};
    }
    return {UnloadLaneVerdict::PickLane, -1};
}

AmsBackendAd5xIfs::UnloadLaneDecision AmsBackendAd5xIfs::unload_lane_decision_locked() const {
    UnloadLaneInputs in;
    in.module = ifs_module_live_.load();
    in.head_loaded = !head_empty_for_unload_routing_locked();
    if (system_info_.current_slot >= 0) {
        in.recorded_lane = system_info_.current_slot;
    } else if (seated_chan_ > 0) {
        in.recorded_lane = seated_chan_ - 1;
    } else if (!in.module && valid_port(ffm_channel_)) {
        in.recorded_lane = ffm_channel_ - 1;
    } else if (in.module || ffm_file_channel_.has_value()) {
        // Not before the file is read: it may name another lane, and declaring this one would
        // overwrite it.
        in.recorded_lane = remembered_unload_lane_locked().value_or(-1);
    }
    in.at_hub_lane = valid_port(module_at_hub_) ? module_at_hub_ - 1 : -1;
    in.present = port_presence_;
    return decide_unload_lane(in);
}

UnloadLaneQuestion AmsBackendAd5xIfs::unload_lane_question() const {
    std::lock_guard<std::mutex> lock(mutex_);
    const UnloadLaneDecision decision = unload_lane_decision_locked();
    UnloadLaneQuestion question;
    if (decision.verdict == UnloadLaneVerdict::ConfirmLane) {
        question.lanes.push_back(decision.lane);
    } else if (decision.verdict == UnloadLaneVerdict::PickLane) {
        for (int i = 0; i < port_count(); ++i) {
            if (port_presence_[static_cast<size_t>(i)]) {
                question.lanes.push_back(i);
            }
        }
    } else if (decision.verdict == UnloadLaneVerdict::ConfirmClear) {
        question.confirm_clear_toolhead = true;
    }
    // With no such record in the file there is no lane the firmware can be told to unload.
    if (question.asks() && !ifs_module_live_.load() && ffm_file_read_ &&
        !ffm_file_channel_.has_value()) {
        question.lanes.clear();
        question.confirm_clear_toolhead = true;
        question.reason = no_lane_record_message();
    }
    return question;
}

std::string AmsBackendAd5xIfs::no_lane_record_message() {
    return lv_tr("The printer reports no lane record, so only clearing the extruder can unload "
                 "it.");
}

AmsBackendAd5xIfs::NativeLaneDispatch
AmsBackendAd5xIfs::native_lane_dispatch(int lane, bool file_read, std::optional<int> file_channel) {
    if (!file_read) {
        return NativeLaneDispatch::RecordUnread;
    }
    if (!file_channel.has_value()) {
        return NativeLaneDispatch::NoRecord;
    }
    if (*file_channel == 0) {
        return NativeLaneDispatch::Declare;
    }
    return *file_channel == lane + 1 ? NativeLaneDispatch::AsRecorded
                                     : NativeLaneDispatch::RecordNamesOther;
}

int AmsBackendAd5xIfs::clear_toolhead_temp_c(int nozzle_target_deci) {
    // The module's clear refuses below 150 C.
    const int target_c = helix::temperature_rules::deci_to_degrees(nozzle_target_deci);
    return target_c >= kClearToolheadMinTempC ? target_c : kClearToolheadFallbackTempC;
}

std::string AmsBackendAd5xIfs::clear_toolhead_gcode(bool module_live, int nozzle_target_deci) {
    const int temp_c = clear_toolhead_temp_c(nozzle_target_deci);
    if (module_live) {
        // Without SLOT= it touches no lane. First the toolhead sensor is switched back on, which a
        // failed operation leaves off and this private macro does not restore.
        return "_IFS_SENSOR_RESUME\n_IFS_CLEAR_EXTRUDER TEMP=" + std::to_string(temp_c);
    }
    // The PRUTOK=0 branch of Z-Mod's _REMOVE_PRUTOK_IFS, which touches no lane. Its public wrapper
    // would take TEMP from lane 0, which has none.
    return "_REMOVE_PRUTOK_IFS PRUTOK=0 TEMP=" + std::to_string(temp_c);
}

OperationStepModel AmsBackendAd5xIfs::get_operation_step_model(StepOperationType op) const {
    // phase_id is the step's index in system_info_.operation_phase. Only heating shows a live
    // temperature.
    const bool unload = (op == StepOperationType::UNLOAD);
    const auto& phases = unload ? kIfsUnloadPhases : kIfsLoadPhases;
    OperationStepModel model;
    model.steps.push_back({lv_tr("Heat nozzle"), 0, false, /*live_temp=*/true, phases[0]});
    if (unload) {
        model.steps.push_back({lv_tr("Cut filament"), 1, false, false, phases[1]});
        model.steps.push_back({lv_tr("Retract"), 2, false, false, phases[2]});
    } else {
        model.steps.push_back({lv_tr("Feed filament"), 1, false, false, phases[1]});
        model.steps.push_back({lv_tr("Purge"), 2, false, false, phases[2]});
    }
    return model;
}

lv_subject_t* AmsBackendAd5xIfs::get_operation_step_index_subject(StepOperationType /*op*/) {
    // AmsState's own operation_phase subject carries the step.
    return AmsState::instance().get_ams_operation_phase_subject();
}

void AmsBackendAd5xIfs::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (ams_action_is_busy(reported_action_)) {
            reported_action_ = AmsAction::IDLE;
            reported_detail_.clear();
        }
        system_info_.operation_phase = -1;
        system_info_.operation_indeterminate = false;
    }
    AmsEngineBackend::on_klipper_restarted();
}

void AmsBackendAd5xIfs::set_phase_heat_target_locked(int target_deci, int temp_deci) {
    // The first target is whatever the nozzle was holding when the job began. A higher one ahead
    // of any filament movement is the macro's own heat-up, so heating is not over.
    const bool head_moved = phase_tracker_.seen_head_drop || phase_tracker_.seen_head_rise;
    if (target_deci > phase_tracker_.target_deci && !head_moved &&
        temp_deci < target_deci - kAtTargetDeci) {
        phase_tracker_.reached_target_once = false;
    }
    phase_tracker_.target_deci = target_deci;
}

void AmsBackendAd5xIfs::on_extruder_temp_locked(int temp_deci, int target_deci) {
    // A frame that repeats the temperature is no progress: a starved feed repeats it too.
    if (temp_deci != last_progress_temp_deci_) {
        last_progress_temp_deci_ = temp_deci;
        note_phase_progress_locked();
    }
    if (target_deci > 0) {
        set_phase_heat_target_locked(target_deci, temp_deci);
    }
    const int target = phase_tracker_.target_deci;
    if (target > 0 && temp_deci >= target - kAtTargetDeci) {
        phase_tracker_.reached_target_once = true;
    }
}

void AmsBackendAd5xIfs::on_head_transition_locked(bool detected) {
    note_phase_progress_locked();
    if (detected) {
        phase_tracker_.seen_head_rise = true;
        return;
    }
    phase_tracker_.seen_head_drop = true;
    // Z-Mod's toolhead unload skips its temperature check, so the nozzle may never reach the
    // target. A strand that left the head was cut all the same.
    phase_tracker_.reached_target_once = true;
}

void AmsBackendAd5xIfs::show_action_locked() {
    AmsAction action = reported_action_;
    std::string detail = reported_detail_;
    int phase = -1;
    if (job_.running()) {
        const IfsPhaseTracker& seen = phase_tracker_;
        const bool head_moved = seen.is_unload ? seen.seen_head_drop : seen.seen_head_rise;
        phase = !seen.reached_target_once ? 0 : head_moved ? 2 : 1;
        action = (seen.is_unload ? kIfsUnloadPhases : kIfsLoadPhases)[static_cast<size_t>(phase)];
        detail = action == AmsAction::HEATING
                     ? heating_detail(seen.target_deci, last_extruder_temp_deci_)
                     : phase_detail(action);
        if (phase != system_info_.operation_phase) {
            note_phase_progress_locked();
        }
    } else if (runout_active_) {
        action = AmsAction::ERROR;
        detail = build_runout_detail_locked();
    }
    system_info_.operation_phase = phase;
    system_info_.operation_detail = std::move(detail);
    report_action_locked(action);
}

void AmsBackendAd5xIfs::report_firmware_locked(AmsAction action, std::string detail) {
    reported_action_ = action;
    reported_detail_ = std::move(detail);
    reported_since_ = std::chrono::steady_clock::now();
    show_action_locked();
}

void AmsBackendAd5xIfs::note_phase_progress_locked() {
    last_phase_progress_time_ = std::chrono::steady_clock::now();
}

void AmsBackendAd5xIfs::refresh_translated_texts() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        show_action_locked();
    }
    AmsEngineBackend::refresh_translated_texts();
}

void AmsBackendAd5xIfs::detect_load_unload_completion(bool head_detected) {
    if (job_.running() ||
        reported_action_ != (head_detected ? AmsAction::LOADING : AmsAction::UNLOADING)) {
        return;
    }
    report_firmware_locked(AmsAction::IDLE);
    PostOpCooldownManager::instance().schedule();
    schedule_zcolor_query(head_detected ? "load_complete_head" : "unload_complete_head");
}

void AmsBackendAd5xIfs::note_head_switch_reading_locked(bool detected) {
    // Called before the new reading is stored.
    const bool was_seen = head_switch_seen_;
    const bool was_present = head_switch_present_;

    if (detected) {
        head_empty_since_.reset();
        if (runout_active_) {
            clear_runout_locked("filament detected at the toolhead again");
        }
        return;
    }

    // Only on the edge, and only when nothing is running: an operation empties the head itself.
    if (!was_seen || !was_present) {
        return;
    }
    if (system_info_.action != AmsAction::IDLE) {
        return;
    }
    head_empty_since_ = std::chrono::steady_clock::now();
    spdlog::debug("{} Toolhead switch cleared while idle - runout candidate armed",
                  backend_log_tag());
}

void AmsBackendAd5xIfs::note_filament_op_dispatch_locked() {
    last_filament_op_dispatch_ = std::chrono::steady_clock::now();
    // This command explains an empty head.
    head_empty_since_.reset();
}

void AmsBackendAd5xIfs::expire_action_locked() {
    const auto now = std::chrono::steady_clock::now();
    system_info_.operation_indeterminate =
        job_.running() && now - last_phase_progress_time_ > kNoProgressLimit;

    if (reported_action_ == AmsAction::SELECTING) {
        if (now - reported_since_ >= kZmodChangeLimit) {
            release_zmod_change_locked("END_CHANGE_FILAMENT never ran");
        } else if (zmod_change_in_job_ && !job_holds_machine_now()) {
            release_zmod_change_locked("the job ended mid-change");
        } else if (klipper_busy_now()) {
            zmod_change_saw_busy_ = true;
        } else if (zmod_change_saw_busy_) {
            // The change is one G-code command, so an idle Klipper stopped it short of
            // END_CHANGE_FILAMENT. Z-Mod's print-start change runs before the job counts as
            // printing, so no job end covers it (#2086).
            release_zmod_change_locked("Klipper went idle mid-change");
        }
    }
    AmsEngineBackend::expire_action_locked();
}

} // namespace helix

#endif // HELIX_HAS_IFS
