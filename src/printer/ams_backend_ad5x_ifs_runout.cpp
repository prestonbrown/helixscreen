// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"
#include "app_globals.h"
#include "core/text_io.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <lvgl.h>

namespace helix {

namespace {

/// True when the printer's job state is PAUSED.
///
/// Reads the same subject handle_status() already uses to pick the
/// Adventurer5M.json poll cadence, so there is one way this backend learns the
/// print state. Null-safe: before PrinterState::init_subjects() (cold boot,
/// non-LVGL unit tests) the accessor returns nullptr and we answer "not paused",
/// which keeps the runout detector inert rather than guessing.
[[nodiscard]] bool print_is_paused() {
    // The LIFECYCLE subject, because the comparison below is against PrintState.
    // These two enums do NOT share numbering — PrintJobState::PAUSED is 2 while
    // PrintState::Paused is 3 — so reading one and casting to the other silently
    // answers "paused" for a COMPLETE job and "not paused" for a real pause.
    if (!get_printer_state().are_subjects_initialized()) {
        return false;
    }
    // PrintState::Paused, not job_holds_machine(): this asks specifically
    // whether the job is PAUSED, which is what makes a head-empty a real runout.
    // derive_print_state() excepts PAUSED from the "a live phase outranks the job
    // state" rule, so this reads the same as the job's own PAUSED state, on the
    // one axis everything else reads.
    return get_printer_state().print_state().get_print_lifecycle() == PrintState::Paused;
}

} // namespace

std::chrono::seconds AmsBackendAd5xIfs::runout_confirm_delay_locked() const {
    // Any of the three switchover paths — stock zMod's ANALOG_PRUTOK,
    // lessWaste's _RUNOUT_HEAD, bambufy's _RUNOUT_HEAD — pauses the print,
    // unloads the spent lane and loads a matching one. Minutes during which the
    // toolhead is legitimately empty on a paused job. Wait it out rather than
    // talking over the recovery the printer is already performing. Stock zMod
    // is always-on (no toggle), so the !has_ifs_vars_ path always qualifies;
    // plugins qualify only when variable_backup reads true.
    if (!has_ifs_vars_ || ifs_backup_variable_.value_or(false)) {
        return kRunoutConfirmDelayWithBackup;
    }
    return kRunoutConfirmDelay;
}

bool AmsBackendAd5xIfs::evaluate_runout_locked() {
    const bool paused = print_is_paused();

    if (runout_active_) {
        // The user resumed, cancelled, or started another job: whatever they did,
        // the paused-with-an-empty-head condition this fault describes is over.
        // Dropping the action back to IDLE is what makes AmsErrorBridge dismiss
        // the recovery modal (it watches the falling edge out of ERROR).
        if (!paused) {
            clear_runout_locked("print is no longer paused");
            return true;
        }
        return false;
    }

    if (!head_empty_since_.has_value()) {
        return false;
    }
    // The SWITCH pair is the authority, never head_filament_ - the motion sensor
    // also writes head_filament_ and reads false on a loaded-but-idle lane.
    if (!head_switch_seen_ || head_switch_present_) {
        head_empty_since_.reset();
        return false;
    }
    // A runout that matters stops the job. While PRINTING the same empty head is
    // the middle of a firmware tool change (A_CHANGE_FILAMENT drops the head
    // sensor partway through), which is exactly the false positive this gate
    // exists to avoid; Klipper queues a PAUSE behind the running macro, so a swap
    // cannot make the job read PAUSED with the head still empty.
    if (!paused) {
        return false;
    }
    // Nothing of ours in flight. phase_tracker_ covers load/unload;
    // action != IDLE additionally covers do_change_tool(), which sets LOADING
    // without arming the tracker.
    if (phase_tracker_.active || system_info_.action != AmsAction::IDLE) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    // eject_lane() and do_unload_filament()'s three early returns leave the
    // backend IDLE and armless, so neither test above sees them. The dispatch
    // stamp does.
    if (now - last_filament_op_dispatch_ < kRunoutOpSuppression) {
        return false;
    }
    if (now - *head_empty_since_ < runout_confirm_delay_locked()) {
        return false;
    }

    // Which lane ran out. The firmware routinely drops its active pointer on a
    // runout (#995 "Extruder: None"), so fall through every seated authority we
    // have rather than reporting -1.
    runout_slot_ = -1;
    if (system_info_.current_slot >= 0) {
        runout_slot_ = system_info_.current_slot;
    } else if (seated_chan_ > 0) {
        runout_slot_ = seated_chan_ - 1;
    } else if (ffm_channel_ > 0) {
        runout_slot_ = ffm_channel_ - 1;
    } else if (persisted_seated_slot_.has_value()) {
        runout_slot_ = *persisted_seated_slot_;
    }

    runout_active_ = true;
    // The cross-backend flag. AmsState gates its runout indicator on
    // (filament_runout && paused), and we only ever raise while paused, so the
    // gate is a no-op here rather than a second condition to satisfy.
    system_info_.filament_runout = true;
    // AmsAction::ERROR is the only edge AmsErrorBridge watches, so it is the only
    // way current_error() ever gets consulted. check_action_timeout() ignores
    // ERROR, so this cannot be re-timed out on top of itself.
    system_info_.action = AmsAction::ERROR;
    system_info_.operation_indeterminate = false;
    set_operation_detail_locked(build_runout_detail_locked());
    spdlog::warn("{} Filament runout: toolhead switch empty for {}s on a paused print "
                 "(lane {}, plugin={}, backup={})",
                 backend_log_tag(),
                 std::chrono::duration_cast<std::chrono::seconds>(now - *head_empty_since_).count(),
                 runout_slot_, has_ifs_vars_ ? var_prefix_ : std::string("none"),
                 backup_state_locked());
    return true;
}

void AmsBackendAd5xIfs::clear_runout_locked(const char* why) {
    head_empty_since_.reset();
    if (!runout_active_) {
        // Not latched, but still clear the cross-backend flag: AmsState reads it
        // on every sync and a stale true would keep the unit-card warning icon lit
        // for a fault that is over.
        system_info_.filament_runout = false;
        return;
    }
    spdlog::info("{} Filament runout cleared ({})", backend_log_tag(), why);
    runout_active_ = false;
    runout_slot_ = -1;
    system_info_.filament_runout = false;
    if (system_info_.action == AmsAction::ERROR) {
        system_info_.action = AmsAction::IDLE;
        set_operation_detail_locked("");
    }
}

bool AmsBackendAd5xIfs::backup_eligible_locked(int slot, int candidate) const {
    if (!valid_slot(slot) || !valid_slot(candidate) || slot == candidate) {
        return false;
    }
    const auto src = static_cast<size_t>(slot);
    if (materials_[src].empty() || colors_[src].empty()) {
        return false; // Nothing to match against; claim nothing.
    }
    const auto lower = [](std::string s) {
        s = helix::text_io::to_lower(s);
        return s;
    };
    const auto idx = static_cast<size_t>(candidate);
    // All three conditions, no partial credit: this is the rule the hint text
    // states, and lessWaste's own switchover is type+colour matched. Offering
    // a "close enough" lane would print the wrong colour.
    return port_presence_[idx] && lower(materials_[idx]) == lower(materials_[src]) &&
           lower(colors_[idx]) == lower(colors_[src]);
}

int AmsBackendAd5xIfs::find_backup_slot_locked(int runout_slot) const {
    for (int i = 0; i < port_count(); ++i) {
        if (backup_eligible_locked(runout_slot, i)) {
            return i;
        }
    }
    return -1;
}

helix::printer::BackupEligibility
AmsBackendAd5xIfs::endless_spool_backup_eligibility(int slot_index, int backup_slot) const {
    using helix::printer::BackupEligibility;
    std::lock_guard<std::mutex> lock(mutex_);
    // Binary on purpose. The firmware matches ffmType and ffmColor exactly, so
    // a lane it will not select is not a choice to offer with a caveat - it is
    // a choice that would silently never fire. No GradeDiffers here.
    return backup_eligible_locked(slot_index, backup_slot) ? BackupEligibility::Eligible
                                                           : BackupEligibility::Incompatible;
}

helix::printer::EndlessSpoolCapabilities AmsBackendAd5xIfs::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    EndlessSpoolCapabilities caps;
    if (!has_ifs_vars_) {
        // Stock zMod's "Infinite Spool Mode" — `ANALOG_PRUTOK`
        // (zmod_ifs.py:cmd_ANALOG_PRUTOK), wired to head_switch_sensor's
        // runout_gcode in ad5x_display_off.cfg. No enable flag — it fires
        // unconditionally on head runout and switches to a slot whose ffmType
        // AND ffmColor both match AND whose port sensor reads present. There is
        // nothing for HelixScreen to write, so FirmwareManaged + ReadOnly.
        // Confirmed from zmod 1.7.1 source and on-device.
        caps.availability = EndlessSpoolAvailability::Available;
        caps.provider = "zmod";
        caps.enabled = EndlessSpoolEnabled::On;
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::FirmwareManaged;
        return caps;
    }

    caps.availability = EndlessSpoolAvailability::Available;
    caps.provider = (var_prefix_ == "bambufy") ? "bambufy" : "lessWaste";
    // Mapped from backup_state_locked() rather than re-derived, so the tri-state
    // the runout log reports and the tri-state the UI renders are one rule.
    // nullopt stays Unknown: flattening it to Off would tell the user no swap
    // will happen when we simply never read the setting.
    switch (backup_state_locked()) {
    case kBackupOn:
        caps.enabled = EndlessSpoolEnabled::On;
        break;
    case kBackupOff:
        caps.enabled = EndlessSpoolEnabled::Off;
        break;
    default:
        caps.enabled = EndlessSpoolEnabled::Unknown;
        break;
    }
    caps.editability = EndlessSpoolEditability::ReadOnly;
    caps.restriction = EndlessSpoolRestriction::PluginReadOnly;
    return caps;
}

std::string AmsBackendAd5xIfs::build_runout_detail_locked() const {
    std::string detail =
        lv_tr("Filament ran out - nothing at the toolhead and the print is paused.");
    detail += " ";
    // The printer refuses RESUME until its toolhead switch reads filament, so
    // the way out has to be said before anything about switchover.
    detail += lv_tr("Load filament to the toolhead, then tap Resume.");
    detail += " ";

    // The "what will switch" suffix is identical across all three modes because
    // the firmware-side rule is identical: ANALOG_PRUTOK (stock zMod) and
    // _RUNOUT_HEAD (lessWaste/bambufy) both require exact material AND exact
    // colour AND port-present. Only the subject of the sentence differs.
    //
    // Each lv_tr() below is a WHOLE sentence with the variable part as `{}`.
    // A fragment with its subject glued on in C++ starts mid-clause ("is
    // installed but ...", "matches."), and no translator can place its verb:
    // German sends the verb to the end of the clause and Japanese reorders the
    // whole thing.
    const auto append_switchover_rule = [&](const std::string& who) {
        detail += fmt::format(lv_tr("{} will switch to a slot whose filament type AND color "
                                    "both match the active spool and whose own port sensor "
                                    "reads filament present."),
                              who);
        const int backup = find_backup_slot_locked(runout_slot_);
        detail += " ";
        if (backup >= 0) {
            detail += fmt::format(lv_tr("{} matches."), helix::ui::lane_label(lane_noun(), backup));
        } else {
            detail += lv_tr("No slot currently matches.");
        }
    };

    if (!has_ifs_vars_) {
        // Stock zMod "Infinite Spool Mode" (ANALOG_PRUTOK) — always on, no toggle.
        append_switchover_rule(lv_tr("Infinite Spool Mode"));
        return detail;
    }

    // i18n: do not translate — plugin names as their authors spell them.
    const std::string plugin_name = (var_prefix_ == "bambufy") ? "bambufy" : "lessWaste";
    if (!ifs_backup_variable_.has_value()) {
        detail += fmt::format(lv_tr("{} is installed, but its Endless Spool setting could not be "
                                    "read - do not count on Endless Spool."),
                              plugin_name);
        return detail;
    }
    if (!*ifs_backup_variable_) {
        detail += fmt::format(lv_tr("{} is installed but its Endless Spool setting is turned off, "
                                    "so nothing will switch on runout."),
                              plugin_name);
        return detail;
    }

    append_switchover_rule(plugin_name);
    return detail;
}

} // namespace helix

#endif // HELIX_HAS_IFS
