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

/// The heating phase's status line in the current language. The target and
/// the current temperature are independently optional (0 until an extruder
/// frame or a RESPOND line reports one), so it names only what is known.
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

/// Runout recovery purge on a printer without zMod's bin macros: 50 mm of fresh
/// filament at 10 mm/s, in place. Same numbers as the shared purge fallback
/// (filament_purge_fallback_gcode()). A bare `G1 E` needs no homing, so it
/// cannot reach the loadcell `_G28` that shuts the AD5X down mid-job (see
/// build_recovery_actions()).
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

/// What each synthesized phase projects to, by the phase index the tracker
/// publishes. The step model and the tracker's action both read these, so the
/// two cannot disagree.
constexpr std::array kIfsUnloadPhases{AmsAction::HEATING, AmsAction::CUTTING, AmsAction::UNLOADING};
constexpr std::array kIfsLoadPhases{AmsAction::HEATING, AmsAction::LOADING, AmsAction::PURGING};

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
    // zMod's `_G28` homes only when an axis is unhomed, and `_GOTO_TRASH` is the
    // same park its own pause uses. A job holding the machine has homed already,
    // and homing then would probe the loadcell nozzle down into the part.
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

AmsError AmsBackendAd5xIfs::do_load_filament(int slot_index) {
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }

    int port = slot_index + 1;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        note_filament_op_dispatch_locked();
        system_info_.action = AmsAction::HEATING;
        action_start_time_ = std::chrono::steady_clock::now();
        begin_phase_tracking_locked(/*is_unload=*/false);
        // Swap detection (#1065): if another lane is
        // currently seated, INSERT_PRUTOK_IFS will run an implicit UNLOAD of
        // it before loading the new lane. The default 90s LOADING budget
        // would fire mid-swap; flip swap_expected so check_action_timeout
        // applies kSwapLoadingTimeoutSeconds, and on_head_transition_locked
        // resets the LOADING clock when the implicit-unload head drop fires.
        // seated_chan_ is the live seated-port authority (1-based; 0 = none).
        if (seated_chan_ > 0 && seated_chan_ != port) {
            phase_tracker_.swap_expected = true;
            phase_tracker_.swap_port = port;
            spdlog::info("{} Load slot {} while slot {} seated — swap_expected "
                         "(extended LOADING budget + head-drop clock reset)",
                         backend_log_tag(), slot_index, seated_chan_ - 1);
        }
        apply_phase_action_locked();
    }
    // Publish the busy state immediately (lock released) so the sidebar action
    // buttons hide and the context menu disables before the user can re-tap —
    // the action moved IDLE→HEATING above, so a STATE_CHANGED is always due.
    emit_event(EVENT_STATE_CHANGED);
    spdlog::info("{} Loading filament from port {}", backend_log_tag(), port);
    // Finalize on the macro's own completion (its gcode ack). INSERT_PRUTOK_IFS
    // is a linear, synchronous zmod macro (home → heat → feed → purge → unclamp);
    // it acks only after the purge fully runs. Like the unload, the synthesized
    // Purge phase has no sensor event and the confirming query can silently fail
    // on native ZMOD — without this the load sticks at Purge until the 90s
    // timeout flips to ERROR.
    //
    // ensure_homed_then() WITHOUT skip_homing does not double-home (#1248): the
    // macro's leading _G28 is conditional on homed_axes, so once our G28 has
    // run it falls through - one home either way.
    if (ifs_module_live_.load()) {
        // Standalone module: IFS_LOAD SLOT=n is the whole choreography - heat
        // to the slot material's own handling temperature (no TEMP= needed),
        // unload whichever lane is seated, feed to the toolhead sensor, then
        // the colour-distance-scaled purge. Same ack-finalize contract as the
        // zmod macro below: the ack fires only after the purge fully ran.
        return dispatch_load_macro("IFS_LOAD SLOT=" + std::to_string(port));
    }
    return dispatch_load_macro("INSERT_PRUTOK_IFS PRUTOK=" + std::to_string(port));
}

AmsError AmsBackendAd5xIfs::dispatch_load_macro(std::string gcode) {
    auto token = lifetime_.token();
    const auto on_failure = [this, token](bool sent) {
        return [this, token, sent](const MoonrakerError& err) {
            token.defer("Ad5xIfsBackend::load_macro_failed", [this, err, sent]() {
                fail_op_after_macro(/*is_unload=*/false, err, /*may_still_run=*/sent);
            });
        };
    };
    return ensure_homed_then(
        std::move(gcode), [this]() { finalize_op_after_macro(/*is_unload=*/false); },
        on_failure(/*sent=*/true), IMoonrakerAPI::kAmsOperationTimeoutMs, /*skip_homing=*/false,
        /*silent=*/true,
        // The firmware's own `!!` error is the user-facing report; this
        // callback only moves the op to ERROR.
        /*caller_surfaces_errors=*/false,
        // A homing move that failed or timed out: the macro was never sent.
        on_failure(/*sent=*/false));
}

AmsError AmsBackendAd5xIfs::do_unload_filament(int slot_index) {
    bool head_empty;
    int current_slot;
    int seated_slot; // 0-based slot of the IFS_STATUS-seated port (-1 = none)
    UnloadLaneDecision decision;
    bool ffm_file_read;
    std::optional<int> ffm_file_channel;
    int nozzle_target_deci;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Stamp here, at the top, and not in the heated-unload branch below:
        // three of the four exits from this function route to eject_lane()
        // without ever touching phase_tracker_ or system_info_.action, so the
        // backend stays IDLE through an operation that legitimately empties the
        // toolhead. The stamp is what stops the runout detector reading that as
        // an unattended runout (#1250).
        note_filament_op_dispatch_locked();
        // Snapshot the routing decision under the lock, then act unlocked (the
        // eject/gcode paths re-acquire mutex_). NOT head_filament_ on its own:
        // the motion sensor also writes it and false-negatives on a loaded-idle
        // lane, and reading that as "empty" cold-ejects seated filament.
        head_empty = head_empty_for_unload_routing_locked();
        current_slot = system_info_.current_slot;
        seated_slot = seated_chan_ > 0 ? seated_chan_ - 1 : -1;
        decision = unload_lane_decision_locked();
        ffm_file_read = ffm_file_read_;
        ffm_file_channel = ffm_file_channel_;
        nozzle_target_deci = last_extruder_target_deci_;
    }
    const bool module_live = ifs_module_live_.load();
    bool clear_toolhead = slot_index == kClearToolheadSlot;

    // A specific slot that is NOT the firmware's active slot is never seated at
    // the toolhead — its filament sits in the lane, not the nozzle. Route it to a
    // cold per-lane eject (IFS_F11 on that port) instead of the heated
    // _IFS_REMOVE_CURRENT_PRUTOK, which resolves the channel from FFMInfo.channel
    // and backs out whatever is actually at the nozzle regardless of slot index.
    // Without this, "unload channel 1" while channel 3 is loaded heats the nozzle
    // and backs out channel 3, never touching channel 1, then stalls.
    // Fall through to the toolhead unload only when the slot IS
    // the active one (slot_index == current_slot), the caller asked to unload
    // whatever is active (slot_index < 0), or the firmware has lost its active
    // pointer while the head is loaded (current_slot < 0) — the unknown-origin
    // recovery case where removing the head is the intended action (see
    // can_unload_from_toolhead()).
    //
    // current_slot is derived through tool_map_/active_tool_; on the plugin path
    // it is owned by save_variables and can point at the wrong slot loaded-idle.
    // IFS_STATUS "Chan" is the physically seated port and is trusted directly: if
    // the tapped slot IS the seated channel, it must take the heated toolhead
    // unload even when current_slot disagrees — otherwise we cold-eject a seated,
    // un-cut filament and grind it (#981).
    if (slot_index >= 0 && current_slot >= 0 && slot_index != current_slot &&
        slot_index != seated_slot) {
        spdlog::info("{} Unload requested for non-active slot {} (active slot {}, seated slot {}) "
                     "-> cold lane eject",
                     backend_log_tag(), slot_index, current_slot, seated_slot);
        return eject_lane(slot_index);
    }

    // Firmware dropped its active pointer (current_slot < 0) but IFS_STATUS still
    // reports a physically seated port. Trust Chan as the seated authority: a tap
    // on a NON-seated slot must cold-eject that lane, not toolhead-cut the seated
    // one (a wrong-lane heat+cut). A tap ON the seated slot
    // falls through to the heated toolhead unload below. When neither authority
    // knows the seated slot (both < 0) we keep the existing unknown-origin recovery
    // (toolhead cut) untouched.
    if (slot_index >= 0 && current_slot < 0 && seated_slot >= 0 && slot_index != seated_slot) {
        spdlog::info("{} Unload requested for non-seated slot {} (no active slot, seated slot {}) "
                     "-> cold lane eject",
                     backend_log_tag(), slot_index, seated_slot);
        return eject_lane(slot_index);
    }

    // No filament seated at the nozzle: the toolhead unload would be a firmware
    // no-op. IFS_REMOVE_CURRENT_PRUTOK — and the _IFS_REMOVE_CURRENT_PRUTOK macro
    // that wraps it — early-returns when get_extruder_sensor() reads empty
    // (zmod_ifs.py:1149), so ZMOD homes (_G28) and then does nothing:
    // the user sees "homes and nothing happens." The filament is still in the lane, not the
    // toolhead, so route to the cold per-lane retract instead of a guaranteed
    // no-op (7AC4SDEX: head_switch_sensor empty, ifs_motion_sensor present — the
    // switch pair still calls that empty, so 7AC4SDEX keeps this branch).
    if (head_empty && clear_toolhead) {
        spdlog::info("{} Toolhead clear with empty toolhead sensor -> nothing to unload",
                     backend_log_tag());
        return AmsError(AmsResult::WRONG_STATE, "unload_filament: head sensor empty",
                        lv_tr("Nothing to unload: no filament at the nozzle"));
    }
    if (head_empty) {
        // "Unload whatever is active" (slot_index < 0) needs a concrete lane for
        // the cold eject — resolve through the seated channel, then the active
        // slot. Passing -1 through to eject_lane() fails validate_slot_index(),
        // and a caller that discards that error freezes the sidebar in "Heating".
        int eject_slot = slot_index >= 0    ? slot_index
                         : seated_slot >= 0 ? seated_slot
                                            : current_slot;
        if (eject_slot < 0) {
            spdlog::info("{} Unload with empty toolhead sensor and no seated/active lane -> "
                         "nothing to unload",
                         backend_log_tag());
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: head sensor empty, no seated or active lane",
                            lv_tr("Nothing to unload: no filament at the nozzle"));
        }
        spdlog::info("{} Unload with empty toolhead sensor -> cold lane eject (slot {})",
                     backend_log_tag(), eject_slot);
        return eject_lane(eject_slot);
    }

    // With no live active slot, decide_unload_lane() names the lane from the
    // records (#1324). Anything only the user can answer - which lane, or
    // whether to clear the extruder alone - is refused here, before anything
    // heats, and the caller asks (unload_lane_question()).
    int lane = slot_index;
    if (!clear_toolhead && slot_index < 0 && current_slot < 0) {
        switch (decision.verdict) {
        case UnloadLaneVerdict::UnloadLane:
            lane = decision.lane;
            break;
        case UnloadLaneVerdict::ConfirmClear:
            spdlog::info("{} Toolhead unload with no lane holding filament -> refused, the "
                         "extruder clear must be confirmed",
                         backend_log_tag());
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: only an extruder clear is possible, unconfirmed",
                            lv_tr("Confirm clearing the extruder to unload it"));
        case UnloadLaneVerdict::ConfirmLane:
        case UnloadLaneVerdict::PickLane:
            spdlog::info("{} Toolhead unload with no active, seated or remembered lane -> "
                         "refused, the lane must be chosen",
                         backend_log_tag());
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: no lane names the filament in the toolhead",
                            lv_tr("Choose which lane is in the toolhead to unload it"));
        case UnloadLaneVerdict::NotToolhead:
            break;
        }
    }
    // The module's IFS_UNLOAD is always told the lane: bare, it falls back on
    // its own records, which can disagree with the active slot shown here.
    if (module_live && !clear_toolhead && lane < 0 && current_slot >= 0) {
        lane = current_slot;
    }

    // Native ZMOD unloads the lane in FFMInfo.channel. With no active slot
    // that record has to be the lane being unloaded, and only the file says
    // what it holds: Helix's own copy is zeroed on an eject while the file
    // keeps the ejected lane.
    bool declare_lane = false;
    if (!module_live && !clear_toolhead && lane >= 0 && current_slot < 0) {
        switch (native_lane_dispatch(lane, ffm_file_read, ffm_file_channel)) {
        case NativeLaneDispatch::AsRecorded:
            break;
        case NativeLaneDispatch::Declare:
            declare_lane = true;
            break;
        case NativeLaneDispatch::RecordUnread:
            spdlog::info("{} Toolhead unload of slot {} before FFMInfo was read -> refused, "
                         "re-reading",
                         backend_log_tag(), lane);
            read_adventurer_json();
            return AmsError(AmsResult::WRONG_STATE, "unload_filament: FFMInfo.channel not read yet",
                            lv_tr("Still reading the printer's lane record. Try again in a "
                                  "moment."));
        case NativeLaneDispatch::NoRecord:
            spdlog::info("{} Toolhead unload of slot {} with no FFMInfo.channel in the file -> "
                         "refused, only the extruder clear can run",
                         backend_log_tag(), lane);
            return AmsError(AmsResult::WRONG_STATE,
                            "unload_filament: Adventurer5M.json has no FFMInfo.channel",
                            no_lane_record_message());
        case NativeLaneDispatch::RecordNamesOther:
            spdlog::info("{} Toolhead unload of slot {} while FFMInfo.channel={} -> refused",
                         backend_log_tag(), lane, ffm_file_channel.value_or(0));
            return AmsError(
                AmsResult::WRONG_STATE, "unload_filament: FFMInfo.channel names another lane",
                fmt::format(fmt::runtime(lv_tr("The printer records lane {} in the toolhead, "
                                               "not this one")),
                            ffm_file_channel.value_or(0)));
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::HEATING;
        action_start_time_ = std::chrono::steady_clock::now();
        begin_phase_tracking_locked(/*is_unload=*/true);
        apply_phase_action_locked();
    }
    // Publish the busy state immediately (lock released) so the sidebar action
    // buttons hide and the context menu disables before the user can re-tap.
    // Without this, the busy action is not surfaced until the next ~1.4s status
    // frame, leaving a window where a second tap hits the busy precondition and
    // produces the confusing "Unload failed: AMS is busy" toast (7L44W2B7). The
    // action moved IDLE→HEATING above, so a STATE_CHANGED is always due.
    emit_event(EVENT_STATE_CHANGED);

    // Dispatch ZMOD's own toolhead-unload macro rather than reconstructing it.
    // _IFS_REMOVE_CURRENT_PRUTOK is the firmware's "Remove from extruder" button
    // (observed working on hardware): it self-homes
    // (_G28), calls IFS_REMOVE_CURRENT_PRUTOK with NEED_TRASH=1
    // BYPASS_TEMPERATURE_CHECK=1, then resets the hotend to 0 and refreshes
    // color. Send it raw via execute_gcode(), never the bare Python command -
    // that skips the trash drop and leaves the nozzle hot. Verified against the
    // device cfg and ZMOD v1.7.1.
    //
    // Raw rather than ensure_homed_then() because the macro's own _G28 already
    // covers the unhomed case, so our G28 would add nothing. _G28 is conditional
    // on homed_axes and no-ops once we have homed (see filament_ops_self_home()
    // in the header).
    spdlog::info("{} Unloading filament from toolhead (slot {}, current_slot {}, seated_slot {}, "
                 "head_empty {})",
                 backend_log_tag(), slot_index, current_slot, seated_slot, head_empty);
    // Finalize on the macro's own completion (its gcode ack). The synthesized
    // Retract phase has no sensor event, and the IFS_STATUS Chan==0 / GET_ZCOLOR
    // confirm can silently fail on native ZMOD — leaving the op stuck at Retract
    // until the 90s timeout flips it to ERROR. The
    // macro ack is the reliable "unload fully ran" signal.
    auto on_complete = [this]() { finalize_op_after_macro(/*is_unload=*/true); };
    // A refusal for want of an IMoonrakerAPI runs on_error on this stack, so
    // the failure still hops to main itself.
    auto token = lifetime_.token();
    auto on_error = [this, token](const MoonrakerError& err) {
        token.defer("Ad5xIfsBackend::unload_macro_failed",
                    [this, err]() { fail_op_after_macro(/*is_unload=*/true, err); });
    };
    AmsError result;
    if (clear_toolhead) {
        spdlog::info("{} No lane can be named for the toolhead filament -> clearing the "
                     "extruder only",
                     backend_log_tag());
        result = execute_gcode(clear_toolhead_gcode(module_live, nozzle_target_deci), on_complete,
                               on_error);
    } else if (module_live) {
        // Standalone module: IFS_UNLOAD takes the nozzle contents back into the
        // lane and leaves it threaded (70 mm), resolving the heat from the
        // slot's material.
        std::string cmd = "IFS_UNLOAD";
        if (lane >= 0) {
            cmd += " SLOT=";
            cmd += std::to_string(lane + 1); // DISPLAY_NUMBERING_OK: gcode wire, not a label
        }
        result = execute_gcode(std::move(cmd), on_complete, on_error);
    } else {
        // _IFS_REMOVE_CURRENT_PRUTOK unloads the lane in FFMInfo.channel and
        // does nothing at all when that is 0, so a 0 gets the lane declared
        // first: SET_EXTRUDER_SLOT only writes FFMInfo.channel and moves nothing.
        std::string cmd;
        if (declare_lane) {
            cmd = "SET_EXTRUDER_SLOT SLOT=" +
                  std::to_string(lane + 1) + // DISPLAY_NUMBERING_OK: gcode wire, not a label
                  "\n";
        }
        cmd += "_IFS_REMOVE_CURRENT_PRUTOK";
        result = execute_gcode(std::move(cmd), on_complete, on_error);
    }
    // Backup re-query: for inactive-slot unloads on native ZMOD the head
    // sensor never changes, so detect_load_unload_completion() won't fire.
    // schedule_zcolor_query() coalesces with any trigger from the gcode
    // stream listener, so this is cheap when they overlap.
    schedule_zcolor_query("toolhead_unload");
    return result;
}

bool AmsBackendAd5xIfs::slot_unloads_to_toolhead(int slot_index, bool /*loaded_hint*/) const {
    int current_slot;
    int seated_slot;
    bool head_empty;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current_slot = system_info_.current_slot;
        seated_slot = seated_chan_ > 0 ? seated_chan_ - 1 : -1;
        head_empty = head_empty_for_unload_routing_locked();
    }
    // MUST mirror unload_filament()'s eject-vs-toolhead routing so the context
    // menu labels and dispatches the action correctly (Eject vs Unload). Any
    // divergence is caught by the "label matches routing" unit test. The
    // recovery-broadened loaded_hint (can_unload_from_toolhead returns true for
    // every slot when current_slot < 0 && head loaded) is intentionally ignored
    // here — the seated channel is the authority.
    if (slot_index >= 0 && current_slot >= 0 && slot_index != current_slot &&
        slot_index != seated_slot)
        return false; // cold lane eject (existing #981 guard)
    if (slot_index >= 0 && current_slot < 0 && seated_slot >= 0 && slot_index != seated_slot)
        return false; // firmware dropped pointer, seated known -> cold eject (5HR3HHS6)
    if (head_empty)
        return false; // empty toolhead -> cold lane eject
    return true;      // heated toolhead unload (cut)
}

void AmsBackendAd5xIfs::finalize_op_after_macro(bool is_unload) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // Only finalize the op WE started and that is still in flight. If a
        // confirming IFS_STATUS / GET_ZCOLOR query already finalized it, or the
        // user moved on, phase_tracker_ is no longer our op — do nothing.
        if (phase_tracker_.active && phase_tracker_.is_unload == is_unload) {
            spdlog::info("{} {} macro complete (gcode ack) -> IDLE", backend_log_tag(),
                         is_unload ? "Unload" : "Load");
            system_info_.action = AmsAction::IDLE;
            if (is_unload) {
                clear_head_loaded_after_unload_locked();
                // Unlike the Chan/GET_ZCOLOR finalize paths (which refresh slots
                // in their own loops), this gcode-ack path otherwise wouldn't —
                // so the just-cleared head wouldn't reach the cached slot status.
                for (int i = 0; i < port_count(); ++i) {
                    update_slot_from_state(i);
                }
            }
            end_phase_tracking_locked();
            set_operation_detail_locked("");
            changed = true;
        }
    }
    if (changed) {
        PostOpCooldownManager::instance().schedule();
        // Reconcile presence/colours now that the lane state changed (drives the
        // present<->absent override-clear via GET_ZCOLOR / IFS_STATUS Ports).
        schedule_zcolor_query(is_unload ? "unload_macro_complete" : "load_macro_complete");
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendAd5xIfs::fail_op_after_macro(bool is_unload, const MoonrakerError& err,
                                            bool may_still_run) {
    if (may_still_run && err.type == MoonrakerErrorType::TIMEOUT) {
        return;
    }
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_tracker_.active && phase_tracker_.is_unload == is_unload) {
            spdlog::warn("{} {} macro failed -> ERROR: {}", backend_log_tag(),
                         is_unload ? "Unload" : "Load", err.message);
            system_info_.action = AmsAction::ERROR;
            system_info_.operation_indeterminate = false;
            end_phase_tracking_locked();
            if (!err.message.empty()) {
                set_operation_detail_locked(err.message);
            }
            changed = true;
        }
    }
    if (changed) {
        schedule_zcolor_query(is_unload ? "unload_macro_failed" : "load_macro_failed");
        emit_event(EVENT_STATE_CHANGED);
    }
}

AmsError AmsBackendAd5xIfs::do_select_slot(int slot_index) {
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }

    // Standalone module: it has no point-without-load command — selection IS a
    // load there (T<n> / IFS_SELECT wrap IFS_LOAD). SET_EXTRUDER_SLOT is zmod
    // vocabulary and would draw "Unknown command" from the console, so decline
    // rather than silently doing nothing (or worse, feeding filament from a
    // tap that promised not to).
    if (ifs_module_live_.load()) {
        return AmsError(AmsResult::NOT_SUPPORTED,
                        "select_slot: the standalone IFS module has no load-free selection",
                        lv_tr("This firmware can only switch slots by loading them"));
    }

    int port = slot_index + 1; // DISPLAY_NUMBERING_OK: 1-based SET_EXTRUDER_SLOT gcode parameter
    spdlog::info("{} Selecting port {}", backend_log_tag(), port);
    return execute_gcode("SET_EXTRUDER_SLOT SLOT=" + std::to_string(port));
}

AmsError AmsBackendAd5xIfs::do_change_tool(int tool_number) {
    if (tool_number < 0 || tool_number >= kToolMapSize) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }

    int port;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        port = tool_map_[static_cast<size_t>(tool_number)];
    }

    if (!valid_port(port)) {
        return AmsErrorHelper::invalid_parameter("Tool " + helix::ui::tool_label(tool_number) +
                                                 " is not mapped to any port");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        note_filament_op_dispatch_locked();
        system_info_.action = AmsAction::HEATING;
        action_start_time_ = std::chrono::steady_clock::now();
        // A change is a load that first unloads whatever is seated: the head
        // sensor drops and rises partway through and neither ends it. The
        // tracker may be armed only because dispatch_load_macro() below hears
        // the macro's own answer; without that nothing would end the op but
        // the timeout.
        begin_phase_tracking_locked(/*is_unload=*/false);
        phase_tracker_.swap_expected = true;
        phase_tracker_.swap_port = port;
        apply_phase_action_locked();
    }
    // Publish the busy state immediately, matching do_load_filament() and
    // do_unload_filament(): the next status frame is ~1.4 s away.
    emit_event(EVENT_STATE_CHANGED);
    spdlog::info("{} Changing to tool T{} (port {})", backend_log_tag(), tool_number, port);
    if (ifs_module_live_.load()) {
        // Standalone module: T<n> IS the tool change (T0..T3 -> IFS_SELECT
        // SLOT=1..4, with the mid-print save/restore IFS_SELECT wraps around
        // IFS_LOAD). The mapping lives in the module's macros, so send the
        // slicer spelling rather than re-deriving the slot here; the identity
        // tool_map_ the latch installs keeps port == tool_number + 1 anyway.
        // HEAD_LABEL_OK: the IFS module's own T<n> is its lane change into its one nozzle
        return dispatch_load_macro("T" + std::to_string(tool_number));
    }
    // dispatch_load_macro() homes first, and NOT because A_CHANGE_FILAMENT
    // is known to need it. Unlike INSERT_PRUTOK_IFS / _IFS_REMOVE_CURRENT_PRUTOK,
    // this macro is not in the ZMOD tree at all: ZMOD ships CHANGE_FILAMENT and
    // _A_CHANGE_FILAMENT as RESPOND-only stubs and drives its own swaps through
    // INSERT_PRUTOK_IFS (zmod_color.py). A_CHANGE_FILAMENT comes from the stock
    // FlashForge config, which we have no copy of, so whether it self-homes is
    // unverified in either direction. Homing first is the safe side of that
    // unknown: an extra conditional _G28 costs nothing, while skipping ours in
    // front of a macro that does NOT self-home hands Klipper toolhead moves on
    // unhomed axes. Do not "fix" this to skip_homing=true without the cfg.
    return dispatch_load_macro("A_CHANGE_FILAMENT CHANNEL=" + std::to_string(port));
}

AmsError AmsBackendAd5xIfs::eject_lane(int slot_index) {
    int len = filament_eject_default_.first;
    int speed = filament_eject_default_.second;
    std::string material;
    // The module's IFS_EJECT of its own loaded lane also clears the extruder,
    // heated to TEMP=, else the slot material's temperature, else the nozzle
    // target, and raises an error with none of them. An unlabelled lane has no
    // material temperature, so name one.
    std::optional<int> eject_temp_c;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        AmsError precondition = check_preconditions();
        if (!precondition) {
            return precondition;
        }

        // A cold lane eject leaves system_info_.action IDLE, so it is invisible
        // to every "is something in flight" test the runout detector could make.
        // The dispatch stamp is that test (#1250).
        note_filament_op_dispatch_locked();

        if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
            return err;
        }

        // Refuse to cold-eject the lane currently seated at the toolhead: the
        // backward retract would fight the loaded filament. Mirror AFC's wording
        // so the UI surfaces a consistent message across backends.
        //
        // Shares head_empty_for_unload_routing_locked() with unload_filament()'s
        // router by necessity, not tidiness: the router sends an empty-head
        // unload HERE, so a refusal keyed on a different notion of "empty" could
        // reject the very call it just routed, and tell the user to "unload from
        // the toolhead first" for an unload that is already trying. Sharing the
        // predicate also closes the direct-Eject-tap half of the grinding hazard:
        // a motion-sensor false negative lets head_filament_ read false on
        // a seated lane and wave the cold retract straight through.
        if (system_info_.current_slot == slot_index && !head_empty_for_unload_routing_locked()) {
            return AmsError(AmsResult::WRONG_STATE, "Lane is loaded in toolhead",
                            lv_tr("Unload from toolhead first"), lv_tr("Use Unload before Eject"));
        }

        // Resolve the cold-retract LEN/SPEED from filament.json keyed by the
        // lane's material, falling back to the file's "default" entry (already
        // captured in filament_eject_default_), then to the hardcoded 1000/1200
        // the default pair is initialized to. An empty material or an
        // un-fetched/404 filament.json simply leaves the defaults in place.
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
        // Standalone module: IFS_EJECT SLOT=n is the full per-lane eject
        // (clamp, retract the whole tube at the module's own speed, release),
        // clearing the extruder itself when - and only when - the ejected lane
        // is the loaded one. One command, one ack.
        spdlog::info("{} Eject lane {} (port {}) -> IFS_EJECT", backend_log_tag(), slot_index,
                     port);
        err39 = execute_gcode("IFS_EJECT SLOT=" + port_str +
                                  (eject_temp_c ? " TEMP=" + std::to_string(*eject_temp_c) : ""),
                              finished, failed);
    } else {
        spdlog::info("{} Cold eject lane {} (port {}, material '{}') -> IFS_F24 / IFS_F11 LEN={} "
                     "SPEED={} / IFS_F39",
                     backend_log_tag(), slot_index, port, material, len, speed);

        // Full per-lane eject mirroring zmod's _REMOVE_PRUTOK_IFS macro: clamp
        // the lane (F24) so the gear actually grips, cold-retract the full tube
        // length at the configured speed (F11 — no heat, no homing), then
        // unclamp (F39) so the filament is free to pull out by hand. Three
        // separate execute_gcode() calls in order, propagating the first error.
        // Use the plain execute_gcode() helper (NOT ensure_homed_then(), which
        // is for toolhead moves like load/unload).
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
        // Optimistically reflect the eject locally so the menu updates at once,
        // even if the confirming GET_ZCOLOR/IFS_STATUS poll starves behind the
        // blocking eject gcode on the constrained AD5X (#1065: the ejected lane
        // keeps showing loaded and still offers Eject). IFS_F11 cold-retracts the
        // filament clear of the port silk sensor, so the lane is empty; the
        // scheduled poll re-confirms it when it lands. The lane can't be the
        // seated one (refused above), so clearing its presence never disturbs the
        // seated channel. The Spoolman override is retained (#1071) — only
        // presence drops, mirroring the IFS_STATUS Ports present->absent path.
        bool changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // Belt-and-suspenders (#1065): the firmware doesn't blank
            // FFMInfo.channel / IFS_STATUS Chan on eject, so if a stale seated
            // pointer targets the just-ejected lane, kill the Unload affordance
            // now instead of waiting for the next head-gated poll.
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
        // Port sensors arrive by subscription here, on change only, so an empty
        // reading would have released the hold already.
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

AmsError AmsBackendAd5xIfs::recover() {
    return retire_fault_and_unlock("recover()");
}

AmsError AmsBackendAd5xIfs::reset() {
    // F15 (hard reset) is not exposed as a safe macro, so a reset sends what a
    // recovery sends.
    return retire_fault_and_unlock("reset()");
}

AmsError AmsBackendAd5xIfs::retire_fault_and_unlock(const char* why) {
    // Clear any latched ERROR state first: the user has acknowledged the fault,
    // whatever running_ says.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action == AmsAction::ERROR) {
            spdlog::info("{} {}: clearing ERROR state", backend_log_tag(), why);
            retire_fault_locked(why);
        }
        clear_runout_locked(why);
    }

    auto err = check_preconditions();
    if (!err.success())
        return err;

    // IFS_UNLOCK resets the IFS driver state machine, the safest recovery command.
    // The standalone module's equivalent is IFS_RESET_DRIVER (stepper-driver
    // fault reset).
    const char* cmd = ifs_module_live_.load() ? "IFS_RESET_DRIVER" : "IFS_UNLOCK";
    spdlog::info("{} {}: {}", backend_log_tag(), why, cmd);
    return execute_gcode(cmd);
}

void AmsBackendAd5xIfs::release_zmod_change_locked(const char* reason) {
    spdlog::warn("{} Z-Mod filament change released: {}", backend_log_tag(), reason);
    if (system_info_.action == AmsAction::SELECTING) {
        system_info_.action = AmsAction::IDLE;
        set_operation_detail_locked("");
    }
    zmod_change_owns_action_ = false;
    zmod_change_stale_ = true;
}

bool AmsBackendAd5xIfs::can_cancel_operation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return !zmod_change_owns_action_;
}

void AmsBackendAd5xIfs::apply_zmod_change_macro(const json& status) {
    const std::optional<int> channel = zmod_change_channel(status);
    if (!channel) {
        return;
    }
    const bool changing = *channel != kZmodChangeIdleChannel;
    const bool in_job = job_holds_machine_now();

    bool action_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const AmsAction before = system_info_.action;
        if (changing) {
            // Our own ops drive the action through the phase tracker; this only
            // speaks for a change nothing of ours started.
            if (!zmod_change_stale_ && !phase_tracker_.active &&
                system_info_.action == AmsAction::IDLE) {
                system_info_.action = AmsAction::SELECTING;
                action_start_time_ = std::chrono::steady_clock::now();
                set_operation_detail_locked(TR_NOOP("Changing filament"));
                zmod_change_owns_action_ = true;
                zmod_change_in_job_ = in_job;
                zmod_change_saw_busy_ = klipper_busy_now();
            }
        } else {
            zmod_change_stale_ = false;
            if (zmod_change_owns_action_) {
                if (system_info_.action == AmsAction::SELECTING) {
                    system_info_.action = AmsAction::IDLE;
                    set_operation_detail_locked("");
                }
                zmod_change_owns_action_ = false;
            }
        }
        if (phase_tracker_.active) {
            zmod_change_owns_action_ = false;
        }
        action_changed = system_info_.action != before;
    }
    if (action_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendAd5xIfs::retire_fault_locked(const char* why) {
    system_info_.action = AmsAction::IDLE;
    clear_runout_locked(why);
    if (phase_tracker_.active) {
        end_phase_tracking_locked();
    }
    set_operation_detail_locked("");
}

AmsError AmsBackendAd5xIfs::clear_fault(int /*slot_index*/) {
    auto err = check_preconditions();
    if (!err.success())
        return err;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action != AmsAction::ERROR) {
            return AmsErrorHelper::success();
        }
        // The module reports its driver fault once, on the change into
        // driver_error, so a retired mirror would never come back while the
        // board stays faulted. Only IFS_RESET_DRIVER (recover()) clears it.
        if (module_driver_fault_) {
            return AmsErrorHelper::not_supported("Clearing a module driver fault");
        }
        retire_fault_locked("clear_fault()");
    }
    emit_event(EVENT_STATE_CHANGED);
    // The module firmware has no operation lock and no IFS_UNLOCK.
    if (ifs_module_live_.load()) {
        spdlog::info("{} Fault cleared: ERROR -> IDLE", backend_log_tag());
        return AmsErrorHelper::success();
    }
    spdlog::info("{} Fault cleared: ERROR -> IDLE, IFS_UNLOCK", backend_log_tag());
    return execute_gcode("IFS_UNLOCK");
}

AmsError AmsBackendAd5xIfs::do_cancel() {
    // Cancel is the way out of a running or stuck operation, so the busy and
    // link refusals of check_preconditions() would defeat it: cancel() reaches
    // here only with an operation in flight, and needs only a started backend.
    //
    // With the IFS offline it still goes out. Z-Mod's IFS_UNLOCK runs IFS_F18,
    // whose serial wait yields to Klipper's reactor and gives up after 10 s,
    // then _recover() sends IFS_F112 and IFS_F18 under their own bounded waits
    // before a G-code error comes back. Klipper never hangs, but its G-code
    // queue is held for about 25 s: a cancel during a print with the IFS dead
    // stalls the print's motion that long.
    if (!running_) {
        return AmsErrorHelper::not_connected(std::string(backend_log_tag()) +
                                             " backend not started");
    }
    // The rule the Cancel button follows: a Z-Mod filament change owns the
    // action, and its own macro is moving filament that IFS_UNLOCK would cut.
    if (!can_cancel_operation()) {
        return AmsErrorHelper::busy("a Z-Mod filament change");
    }

    // IFS_UNLOCK to abort current operation; the module's abort is IFS_STOP
    // (stop the board feeding mid-move).
    const char* cancel_cmd = ifs_module_live_.load() ? "IFS_STOP" : "IFS_UNLOCK";
    spdlog::info("{} Cancel: {}", backend_log_tag(), cancel_cmd);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::IDLE;
        clear_runout_locked("cancel()");
        if (phase_tracker_.active) {
            end_phase_tracking_locked();
            set_operation_detail_locked("");
        } else {
            system_info_.operation_phase = -1;
        }
    }
    return execute_gcode(cancel_cmd);
}

std::vector<helix::RecoveryAction>
AmsBackendAd5xIfs::runout_recovery_actions(const RunoutRecoveryInputs& in) {
    std::vector<helix::RecoveryAction> actions;
    const bool offer_load = !in.unit_offline && !in.head_has_filament && !in.load_gcode.empty();

    // The firmware's macro resolves the lane's temperature and heats itself, so
    // the load needs no preheat. Its leading `_G28` homes only an unhomed
    // toolhead, which is why it is offered homed and re-checked on the tap.
    if (offer_load) {
        helix::RecoveryAction load{lv_tr("Load"), in.load_gcode, "ifs::load", "primary"};
        load.requires_homed = true;
        actions.push_back(std::move(load));
    }

    // Resuming extrudes on the very next move, so the hotend has to be up: the
    // post-op cooldown or idle_timeout has usually taken it down by now. With
    // the head empty it is not primary, since the firmware refuses it.
    actions.push_back({lv_tr("Resume"), "RESUME", "ifs::resume",
                       in.head_has_filament ? "primary" : "", /*needs_hot_nozzle=*/true});

    // Clear the tail of the old spool and prime with the new one. Never sends
    // `_G28`: the job is paused with its axes already homed. Hot-only.
    actions.push_back(
        {lv_tr("Purge"), in.purge_gcode, "ifs::purge", "", /*needs_hot_nozzle=*/true});

    // Last resort: release the IFS if it wedged. The stock IFS_UNLOCK only
    // unclamps, moves no filament and is what a plain dismiss sends; the
    // module's IFS_RESET_DRIVER resets its stepper driver, so it reads as danger.
    // It goes to the IFS, so it is not offered while the IFS does not answer.
    if (!in.unit_offline) {
        const bool resets_driver = in.unlock_gcode == "IFS_RESET_DRIVER";
        actions.push_back(
            {lv_tr("Recover"), in.unlock_gcode, "ifs::unlock", resets_driver ? "danger" : ""});
    }
    return actions;
}

std::vector<helix::RecoveryAction> AmsBackendAd5xIfs::build_recovery_actions() const {
    // Caller holds mutex_. Atomic read is safe under the lock.
    const char* unlock_cmd = ifs_module_live_.load() ? "IFS_RESET_DRIVER" : "IFS_UNLOCK";
    if (!runout_active_) {
        // Operation-timeout fault. The unlock command releases the firmware's
        // operation lock; it moves no filament, so it stays tappable on a cold
        // nozzle (needs_hot_nozzle defaults false). It goes to the IFS, so an
        // IFS that does not answer gets no Recover.
        if (!ifs_answering()) {
            return {};
        }
        return {{lv_tr("Recover"), unlock_cmd, "ifs::unlock", "primary"}};
    }

    // Unattended runout: the print is paused with an empty toolhead. The load
    // is the backend's own INSERT_PRUTOK_IFS for the lane that ran out, offered
    // only where print_blocks_filament_load() lets a paused job load, which on
    // the loadcell-Z AD5X means the buried `_G28` is skipped because the
    // toolhead is homed. A home there would probe the nozzle into the part.
    RunoutRecoveryInputs in;
    in.head_has_filament = head_switch_seen_ && head_switch_present_;
    // The lane that ran out held the strand being purged out.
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
        // Title mirrors Happy Hare's runout wording so the two backends read the
        // same on screen. operation_detail carries build_runout_detail_locked()'s
        // text, including the plugin sentence.
        return helix::make_ams_fault_event(
            helix::ErrorSource::IFS, lv_tr("Filament Runout"),
            with_link_note(system_info_.operation_detail.empty()
                               ? std::string(lv_tr("Filament ran out at the toolhead"))
                               : std::string(lv_tr(system_info_.operation_detail.c_str()))),
            build_recovery_actions());
    }
    // A failed load or unload leaves the firmware's own `!!` text as the
    // detail; the wording table says what it means and what to do, in the same
    // words the console copy of that line gets.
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
    // The SWITCH pair is the authority (head_switch_seen_ latches only on a
    // real filament_switch_sensor publish); head_filament_ is conflated with
    // the motion sensor, which reads false on a loaded-but-idle lane — gating
    // on it would misreport a healthy seated lane as unaccounted. Until the
    // switch has ever been seen there is no observation, so no verdict.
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
    // Only one lane fits in the shared path, so filament at the head with lane
    // n holding the hub is lane n's - while lane n still holds filament.
    if (in.module && in.at_hub_lane >= 0 && in.at_hub_lane < kMaxPorts &&
        in.present[static_cast<size_t>(in.at_hub_lane)]) {
        return {UnloadLaneVerdict::UnloadLane, in.at_hub_lane};
    }
    // Presence alone is only a guess: a runout tail or filament fed into the
    // toolhead from outside the IFS breaks it, so the user confirms even a
    // single candidate.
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
        // _IFS_REMOVE_CURRENT_PRUTOK resolves this lane itself.
        in.recorded_lane = ffm_channel_ - 1;
    } else if (in.module || ffm_file_channel_.has_value()) {
        // On native ZMOD the remembered lane stands in only once the file has
        // been read: before that the firmware may record another lane, and
        // declaring this one would overwrite it.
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
    // Native ZMOD names its lane only through FFMInfo.channel. A file read
    // with no such record leaves no lane the firmware can be told to unload,
    // so the extruder clear is the one answer that can run.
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
    // No lane names a material to take a temperature from, so a nozzle the
    // user already heated keeps its target. The module's clear refuses below
    // 150C.
    const int target_c = helix::temperature_rules::deci_to_degrees(nozzle_target_deci);
    return target_c >= kClearToolheadMinTempC ? target_c : kClearToolheadFallbackTempC;
}

std::string AmsBackendAd5xIfs::clear_toolhead_gcode(bool module_live, int nozzle_target_deci) {
    const int temp_c = clear_toolhead_temp_c(nozzle_target_deci);
    if (module_live) {
        // The module's extruder clear (cut, wipe, withdraw) with no SLOT=: it
        // clamps and retracts no lane.
        // The private macro does not restore a toolhead sensor an earlier
        // failed op left muted; every public module entry point does that first.
        return "_IFS_SENSOR_RESUME\n_IFS_CLEAR_EXTRUDER TEMP=" + std::to_string(temp_c);
    }
    // ZMOD's own no-IFS unload, the PRUTOK=0 branch of _REMOVE_PRUTOK_IFS:
    // home, heat, cut, drop the stub in the trash and withdraw the extruder,
    // touching no lane. Called directly because its public wrapper fills TEMP
    // from a lane's config, and lane 0 has none.
    return "_REMOVE_PRUTOK_IFS PRUTOK=0 TEMP=" + std::to_string(temp_c);
}

OperationStepModel AmsBackendAd5xIfs::get_operation_step_model(StepOperationType op) const {
    // The AD5X synthesizes three firmware phases for each direction (see
    // apply_phase_action_locked): unload = Heat → Cut → Retract, load = Heat →
    // Feed → Purge. phase_id matches the operation_phase index (0/1/2) the
    // ams_operation_phase subject carries. Only the Heat step shows a live
    // nozzle temperature. Labels are wrapped in lv_tr() so they are translated
    // and picked up by the string-extraction tooling (mirrors Snapmaker).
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
    // The synthesized phase index (0/1/2) drives the current step directly via
    // AmsState's operation_phase subject — sync_from_backend() copies
    // system_info_.operation_phase into it.
    return AmsState::instance().get_ams_operation_phase_subject();
}

AmsError AmsBackendAd5xIfs::enable_bypass() {
    auto err = check_preconditions();
    if (!err.success())
        return err;
    // The firmware reads these settings at every colour change and print start.
    if (auto printing = refuse_if_printing(/*paused_blocks=*/true); !printing.success()) {
        return printing;
    }
    bool direct_feed = false;
    zmod_direct_feed::Settings current;
    {
        // The head reading the unload routing trusts: filament there is
        // unloaded before bypass takes the path.
        std::lock_guard<std::mutex> lock(mutex_);
        if (!head_empty_for_unload_routing_locked()) {
            return AmsError(AmsResult::WRONG_STATE, "Unload filament first",
                            lv_tr("Filament is still loaded. Unload it before enabling bypass."),
                            "");
        }
        direct_feed = zmod_direct_feed_applies_locked();
        if (direct_feed && !zmod_feed_) {
            // Saving defaults as the user's values would restore over their own.
            return AmsErrorHelper::wrong_state("Z-Mod settings not read yet",
                                               "a save_variables frame");
        }
        current = zmod_feed_.value_or(zmod_direct_feed::Settings{});
    }

    spdlog::info("{} Enabling bypass (external) mode", backend_log_tag());
    if (direct_feed) {
        // Saved before the write, so a write that lands and an app that dies
        // before the next frame still leave the user's values to restore.
        // Settings already feeding direct are not the user's: a second enable
        // keeps the first one's record. REMOVE_FILAMENT is the exception, as
        // no direct-feed mode set before this one changed it.
        if (!zmod_direct_feed::feeds_direct(current)) {
            direct_feed_store_->save(current);
        } else {
            auto record = direct_feed_store_->load();
            if (!record || !record->remove_filament) {
                zmod_direct_feed::Settings kept = record.value_or(current);
                kept.remove_filament = current.remove_filament;
                direct_feed_store_->save(kept);
            }
        }
        return send_bypass_write(zmod_direct_feed::enable_gcode(), true);
    }
    if (!has_ifs_vars_) {
        // No firmware bypass to switch: the mode is ours alone.
        std::lock_guard<std::mutex> lock(mutex_);
        external_mode_ = true;
        return AmsErrorHelper::success();
    }
    return send_bypass_write("_IFS_VARS external=1", true);
}

AmsError AmsBackendAd5xIfs::disable_bypass() {
    auto err = check_preconditions();
    if (!err.success())
        return err;
    if (auto printing = refuse_if_printing(/*paused_blocks=*/true); !printing.success()) {
        return printing;
    }
    bool direct_feed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        direct_feed = zmod_direct_feed_applies_locked();
    }

    spdlog::info("{} Disabling bypass (external) mode", backend_log_tag());
    if (direct_feed) {
        const auto saved = direct_feed_store_->load();
        // The record goes only once the firmware has taken the values back
        // (the completion runs on main); a failed write keeps it for the next
        // attempt, and the router puts Klipper's refusal on screen.
        std::function<void()> on_restored;
        if (saved) {
            on_restored = [this]() { direct_feed_store_->clear(); };
        }
        return send_bypass_write(zmod_direct_feed::restore_gcode(saved), false,
                                 std::move(on_restored));
    }
    if (!has_ifs_vars_) {
        std::lock_guard<std::mutex> lock(mutex_);
        external_mode_ = false;
        return AmsErrorHelper::success();
    }
    return send_bypass_write("_IFS_VARS external=0", false);
}

AmsError AmsBackendAd5xIfs::send_bypass_write(const std::string& gcode, bool target,
                                              std::function<void()> on_answered) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bypass_pending_ = target;
        bypass_write_answered_ = false;
    }
    // Both continuations run on main, behind the frames that came before them.
    AmsError sent = execute_gcode(
        gcode,
        [this, on_answered = std::move(on_answered)]() {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                bypass_write_answered_ = true;
            }
            if (on_answered) {
                on_answered();
            }
        },
        [this](const MoonrakerError&) {
            {
                std::lock_guard<std::mutex> lock(mutex_);
                bypass_pending_.reset();
            }
            emit_event(EVENT_STATE_CHANGED);
        },
        /*silent=*/true);
    if (!sent.success()) {
        std::lock_guard<std::mutex> lock(mutex_);
        bypass_pending_.reset();
    }
    return sent;
}

void AmsBackendAd5xIfs::begin_phase_tracking_locked(bool is_unload) {
    phase_tracker_ = IfsPhaseTracker{};
    phase_tracker_.active = true;
    phase_tracker_.is_unload = is_unload;
    // Seed the indeterminate detector: op just started, so the no-progress clock
    // starts now and the last-progress temp baseline is cleared so the first real
    // extruder frame counts as a value change (#1065).
    last_progress_temp_deci_ = 0;
    note_phase_progress_locked();
    // Seed the heat target from the last-known extruder target if we have one;
    // a RESPOND "Heating the nozzle to N degrees" line or an extruder frame
    // refines it later. With no signal the target stays 0 ("unknown") and the
    // detail string simply omits it - guessing a number here would have the UI
    // assert a target the printer never had.
    if (last_extruder_target_deci_ > 0) {
        phase_tracker_.target_deci = last_extruder_target_deci_;
    }
}

void AmsBackendAd5xIfs::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_tracker_.active) {
            end_phase_tracking_locked();
        }
        system_info_.operation_indeterminate = false;
    }
    AmsSubscriptionBackend::on_klipper_restarted();
}

void AmsBackendAd5xIfs::end_phase_tracking_locked() {
    phase_tracker_ = IfsPhaseTracker{};
    // Clear the step-tracker index so the right-side vertical tracker shows no
    // active step once the operation finalizes back to IDLE.
    system_info_.operation_phase = -1;
}

void AmsBackendAd5xIfs::set_phase_heat_target_locked(int target_deci, int temp_deci) {
    // An op seeds its target from whatever the nozzle was holding when it began. A
    // higher target that arrives before any head transition is the macro's own heat-up,
    // so a "reached" latched on the leftover target no longer counts and HEATING, with
    // its own budget, resumes.
    const bool head_moved = phase_tracker_.seen_head_drop || phase_tracker_.seen_head_rise;
    if (target_deci > phase_tracker_.target_deci && !head_moved &&
        temp_deci < target_deci - 5 /* 0.5°C in deci-degrees */) {
        phase_tracker_.reached_target_once = false;
    }
    phase_tracker_.target_deci = target_deci;
}

void AmsBackendAd5xIfs::on_extruder_temp_locked(int temp_deci, int target_deci) {
    if (!phase_tracker_.active) {
        return;
    }
    // A CHANGED extruder temperature is a genuine progress signal — reset the
    // indeterminate ("Working…") clock. Gating on a value change (not merely on a
    // frame arriving) is what lets a frozen temp subject trip the detector: when
    // the feed starves the value stops changing and the clock elapses past the
    // threshold (#1065). Healthy heating pushes ~1-4 changing frames/sec,
    // so a normal heat keeps resetting and never trips.
    if (temp_deci != last_progress_temp_deci_) {
        last_progress_temp_deci_ = temp_deci;
        note_phase_progress_locked();
    }
    if (target_deci > 0) {
        set_phase_heat_target_locked(target_deci, temp_deci);
    }
    // HEATING completes when current temp reaches within ~0.5°C of target.
    // (CFS uses 5°C/50 deci-degrees; IFS heats from cold so we use a tighter
    // 0.5°C window — the macro doesn't start cutting until it's truly at temp.)
    const int tgt = phase_tracker_.target_deci;
    if (tgt > 0 && temp_deci >= (tgt - 5 /* 0.5°C in deci-degrees */)) {
        if (!phase_tracker_.reached_target_once) {
            phase_tracker_.reached_target_once = true;
            spdlog::info("{} Phase: reached target {}°C", backend_log_tag(),
                         helix::temperature_rules::deci_to_degrees(tgt));
        }
    }
    apply_phase_action_locked();
}

void AmsBackendAd5xIfs::on_head_transition_locked(bool detected) {
    if (!phase_tracker_.active) {
        return;
    }
    // A head-sensor transition (cut/retract begun or filament reached nozzle) is
    // a genuine progress signal for the indeterminate detector (#1065).
    note_phase_progress_locked();
    if (!detected) {
        // Head sensor cleared: cut + retract underway (unload) — advance to the
        // retract phase. The toolhead unload (_IFS_REMOVE_CURRENT_PRUTOK) runs
        // with BYPASS_TEMPERATURE_CHECK and sends no preheat, so the nozzle may
        // never reach target and the heat-completion gate would never trip,
        // pinning the op in HEATING until the 300s timeout. A physical head drop
        // proves the cut/retract has begun, so treat it as heat-complete and let
        // apply_phase_action_locked advance HEATING -> UNLOADING.
        phase_tracker_.seen_head_drop = true;
        phase_tracker_.reached_target_once = true;
        // Swap-aware LOADING clock reset (#1065):
        // INSERT_PRUTOK_IFS with another lane currently seated runs an IMPLICIT
        // UNLOAD before the actual load. The implicit-unload head drop is real
        // progress for a LOAD op — the swap has begun, the new lane's feed
        // hasn't started yet. Without resetting here, the LOADING budget
        // (90s default, 180s with swap_expected) starts counting at heat-
        // complete and times out mid-swap, surfacing a false "Loading error,
        // feeding filament to nozzle (timed out)" popup. apply_phase_action_locked
        // only resets on a phase TRANSITION, but for a LOAD op the head drop
        // doesn't transition the phase (still LOADING) — so we reset here.
        // (For an UNLOAD op the head drop DOES transition CUTTING → UNLOADING,
        // so apply_phase_action_locked's reset covers it and this is a no-op.)
        if (!phase_tracker_.is_unload) {
            action_start_time_ = std::chrono::steady_clock::now();
        }
        spdlog::info("{} Phase: head sensor dropped (cut/retract started{}"
                     ")",
                     backend_log_tag(), phase_tracker_.is_unload ? "" : " — LOAD swap clock reset");
    } else {
        phase_tracker_.seen_head_rise = true;
        spdlog::info("{} Phase: head sensor rose (filament at nozzle)", backend_log_tag());
    }
    apply_phase_action_locked();
    // Fire a confirming GET_ZCOLOR ~now: the macro finishes shortly after the
    // cut/feed, and apply_zcolor_result's extruder_slot view is the early
    // terminal signal that lets us finalize to IDLE within ~1s instead of
    // waiting out the 90s timeout backstop. Safe under mutex_ —
    // schedule_zcolor_query only touches atomics + HttpExecutor (no re-lock).
    schedule_zcolor_query("phase_head_transition");
}

bool AmsBackendAd5xIfs::apply_phase_action_locked() {
    if (!phase_tracker_.active) {
        return false;
    }

    // Step index for the right-side vertical operation tracker, the phase_id
    // get_operation_step_model() emits. AmsState::sync_from_backend() copies it
    // into the ams_operation_phase subject the tracker observes, and the action
    // is that step's projection.
    const int tgt = phase_tracker_.target_deci;
    int phase_index;
    if (!phase_tracker_.reached_target_once) {
        phase_index = 0;
    } else if (!(phase_tracker_.is_unload ? phase_tracker_.seen_head_drop
                                          : phase_tracker_.seen_head_rise)) {
        phase_index = 1;
    } else {
        phase_index = 2;
    }
    const AmsAction synth =
        (phase_tracker_.is_unload ? kIfsUnloadPhases
                                  : kIfsLoadPhases)[static_cast<size_t>(phase_index)];
    system_info_.operation_phase = phase_index;

    // A fixed phrase is stored as its catalog key; the heating line carries live
    // temperatures, so it is composed from a translated format and rebuilt by
    // refresh_translated_texts() on a language switch.
    switch (synth) {
    case AmsAction::HEATING: {
        const int cur = last_extruder_temp_deci_;
        set_composed_detail_locked([tgt, cur] { return heating_detail(tgt, cur); });
        break;
    }
    case AmsAction::CUTTING:
        set_operation_detail_locked(TR_NOOP("Cutting filament"));
        break;
    case AmsAction::UNLOADING:
        set_operation_detail_locked(TR_NOOP("Retracting filament from nozzle"));
        break;
    case AmsAction::LOADING:
        set_operation_detail_locked(TR_NOOP("Feeding filament to nozzle"));
        break;
    case AmsAction::PURGING:
        set_operation_detail_locked(TR_NOOP("Purging old filament"));
        break;
    default:
        set_operation_detail_locked("");
        break;
    }

    bool changed = false;
    if (system_info_.action != synth) {
        spdlog::info("{} Phase synth: {} -> {}", backend_log_tag(),
                     ams_action_to_string(system_info_.action), ams_action_to_string(synth));
        system_info_.action = synth;
        // Reset the timeout clock on every phase transition so each post-heating
        // phase (CUTTING/UNLOADING/LOADING/PURGING) gets its own fresh 90s window
        // rather than inheriting elapsed time from the long heat-up.
        action_start_time_ = std::chrono::steady_clock::now();
        // A phase transition is a genuine progress signal for the indeterminate
        // detector (#1065).
        note_phase_progress_locked();
        changed = true;
    }
    return changed;
}

void AmsBackendAd5xIfs::note_phase_progress_locked() {
    last_phase_progress_time_ = std::chrono::steady_clock::now();
}

void AmsBackendAd5xIfs::set_operation_detail_locked(std::string detail) {
    detail_composer_ = nullptr;
    system_info_.operation_detail = std::move(detail);
}

void AmsBackendAd5xIfs::set_composed_detail_locked(std::function<std::string()> compose) {
    system_info_.operation_detail = compose();
    detail_composer_ = std::move(compose);
}

void AmsBackendAd5xIfs::refresh_translated_texts() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (detail_composer_) {
        system_info_.operation_detail = detail_composer_();
    }
}

void AmsBackendAd5xIfs::detect_load_unload_completion(bool head_detected) {
    // Phase-tracker-driven operations (load/unload WE started) advance phases
    // via on_head_transition_locked rather than completing here — the head
    // drop/rise is an intermediate signal (CUTTING→UNLOADING / LOADING→PURGING),
    // not completion. Finalization happens via the action-timeout backstop +
    // schedule_zcolor_query reconciliation. Skip the legacy snap so the phase
    // sequence isn't short-circuited.
    if (phase_tracker_.active) {
        return;
    }

    // Legacy / external / firmware-initiated path: a head transition completes
    // the operation directly, for backward compatibility.
    if (system_info_.action == AmsAction::LOADING && head_detected) {
        system_info_.action = AmsAction::IDLE;
        spdlog::info("{} Load complete (head sensor triggered)", backend_log_tag());
        PostOpCooldownManager::instance().schedule();
        schedule_zcolor_query("load_complete_head");
    } else if (system_info_.action == AmsAction::UNLOADING && !head_detected) {
        system_info_.action = AmsAction::IDLE;
        spdlog::info("{} Unload complete (head sensor cleared)", backend_log_tag());
        PostOpCooldownManager::instance().schedule();
        schedule_zcolor_query("unload_complete_head");
    }
}

void AmsBackendAd5xIfs::note_head_switch_reading_locked(bool detected) {
    // Reads the PREVIOUS latch values; handle_status calls this before it
    // overwrites head_switch_seen_ / head_switch_present_.
    const bool was_seen = head_switch_seen_;
    const bool was_present = head_switch_present_;

    if (detected) {
        head_empty_since_.reset();
        if (runout_active_) {
            clear_runout_locked("filament detected at the toolhead again");
        }
        return;
    }

    // Arm on a genuine present->absent EDGE only, and only when nothing is in
    // flight. A level test would invent a runout on a printer that booted into a
    // paused job with an empty toolhead, and arming during an operation would
    // attribute that operation's own head drop (a cut, a swap's implicit unload)
    // to a runout.
    if (!was_seen || !was_present) {
        return;
    }
    if (phase_tracker_.active || system_info_.action != AmsAction::IDLE) {
        return;
    }
    head_empty_since_ = std::chrono::steady_clock::now();
    spdlog::debug("{} Toolhead switch cleared while idle - runout candidate armed",
                  backend_log_tag());
}

void AmsBackendAd5xIfs::note_filament_op_dispatch_locked() {
    last_filament_op_dispatch_ = std::chrono::steady_clock::now();
    // Any candidate armed before this dispatch is now unattributable - the
    // operation about to run is a perfectly good explanation for an empty head.
    head_empty_since_.reset();
}

// ensure_homed_then() provided by AmsSubscriptionBackend

void AmsBackendAd5xIfs::check_action_timeout(bool zmod_change_ending) {
    // Indeterminate ("Working…") detector (#1065). While a phase-tracked
    // load/unload is in flight, if no genuine progress signal (temp-VALUE change,
    // head transition, motion, or phase change) has landed within the short
    // INDETERMINATE_THRESHOLD, the shared main-thread status feed has starved and
    // the live "Heat 225/230" number is frozen — raise the flag so the UI swaps
    // the frozen number for an indeterminate busy state instead of showing what
    // reads as a hang. Gated on phase_tracker_.active (a WE-initiated op with a
    // live step tracker) so external/firmware actions — whose progress clock we
    // don't drive — never false-fire. Distinct from the coarse ERROR budgets
    // below (minutes), which flip a genuinely stuck op to ERROR.
    if (phase_tracker_.active) {
        const auto since_progress = std::chrono::steady_clock::now() - last_phase_progress_time_;
        system_info_.operation_indeterminate =
            since_progress > std::chrono::seconds(kIndeterminateThresholdSeconds);
    } else {
        system_info_.operation_indeterminate = false;
    }

    if (zmod_change_owns_action_) {
        const auto held = std::chrono::steady_clock::now() - action_start_time_;
        if (held >= std::chrono::seconds(kSwapLoadingTimeoutSeconds)) {
            release_zmod_change_locked("END_CHANGE_FILAMENT never ran");
        } else if (zmod_change_in_job_ && !job_holds_machine_now()) {
            release_zmod_change_locked("the job ended mid-change");
        } else if (klipper_busy_now()) {
            zmod_change_saw_busy_ = true;
        } else if (zmod_change_saw_busy_ && !zmod_change_ending) {
            // The change chain is one G-code command, so Klipper going idle
            // means it stopped without reaching END_CHANGE_FILAMENT. Z-Mod's
            // print-start change runs before print_stats leaves standby, so
            // no job end ever covers it (#2086).
            release_zmod_change_locked("Klipper went idle mid-change");
        }
    }

    const AmsAction a = system_info_.action;
    // Cover every non-idle operation phase: the legacy LOADING/UNLOADING plus
    // the synthesized HEATING/CUTTING/PURGING the phase tracker drives. Without
    // this, a phased op that finishes on an intermediate phase (e.g. an
    // inactive-slot native-ZMOD unload that never produces a head transition)
    // would never reset to IDLE.
    if (a != AmsAction::LOADING && a != AmsAction::UNLOADING && a != AmsAction::HEATING &&
        a != AmsAction::CUTTING && a != AmsAction::PURGING) {
        return;
    }

    // HEATING from cold legitimately takes ~158s (longer for high-temp
    // materials), so it gets a longer dedicated budget. PURGING likewise runs
    // well past 90s and its clock is reset on motion-sensor activity (#1065). LOADING with
    // swap_expected gets the extended swap budget so the implicit unload before the load doesn't
    // blow the 90s default. Every other phase has its clock reset on transition (see
    // apply_phase_action_locked) and keeps the short 90s window.
    int limit = kActionTimeoutSeconds;
    if (a == AmsAction::HEATING) {
        limit = kHeatingTimeoutSeconds;
    } else if (a == AmsAction::PURGING) {
        limit = kPurgingTimeoutSeconds;
    } else if (a == AmsAction::LOADING && phase_tracker_.swap_expected) {
        // Belt-and-suspenders for the implicit-unload-before-load case. The
        // primary defence is the head-drop reset in on_head_transition_locked;
        // this covers firmware variants where the head sensor doesn't
        // transition reliably during a swap (a ch4→ch2 swap
        // surfaces the false timeout at 90s).
        limit = kSwapLoadingTimeoutSeconds;
    }
    auto elapsed = std::chrono::steady_clock::now() - action_start_time_;
    if (elapsed >= std::chrono::seconds(limit)) {
        spdlog::warn("{} {} timed out after {}s, surfacing ERROR", backend_log_tag(),
                     ams_action_to_string(system_info_.action),
                     std::chrono::duration_cast<std::chrono::seconds>(elapsed).count());
        // Preserve the current operation_detail as the error description so the
        // error-center bridge can show what was happening when the timeout fired.
        std::function<std::string()> what = detail_composer_;
        if (!what && !system_info_.operation_detail.empty()) {
            what = [key = system_info_.operation_detail] {
                return std::string(lv_tr(key.c_str()));
            };
        }
        system_info_.action = AmsAction::ERROR;
        // The op is resolving to ERROR — it is no longer merely "Working…".
        system_info_.operation_indeterminate = false;
        if (phase_tracker_.active) {
            end_phase_tracking_locked();
        }
        if (what) {
            set_composed_detail_locked([what] { return what() + lv_tr(" (timed out)"); });
        } else {
            set_operation_detail_locked(TR_NOOP("Filament operation timed out"));
        }
    }
}

} // namespace helix

#endif // HELIX_HAS_IFS
