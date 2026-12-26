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

/// The job is paused, which is what makes an empty head a runout. False before PrinterState's
/// subjects exist.
[[nodiscard]] bool print_is_paused() {
    // The lifecycle subject: PrintJobState and PrintState number their values differently.
    if (!get_printer_state().are_subjects_initialized()) {
        return false;
    }
    return get_printer_state().print_state().get_print_lifecycle() == PrintState::Paused;
}

} // namespace

std::chrono::seconds AmsBackendAd5xIfs::runout_confirm_delay_locked() const {
    // The switchover itself pauses, unloads and loads a matching lane.
    if (!has_ifs_vars_ || ifs_backup_variable_.value_or(false)) {
        return kRunoutConfirmDelayWithBackup;
    }
    return kRunoutConfirmDelay;
}

bool AmsBackendAd5xIfs::evaluate_runout_locked() {
    const bool paused = print_is_paused();

    if (runout_active_) {
        // Resumed, canceled or another job: the fault is over.
        if (!paused) {
            clear_runout_locked("print is no longer paused");
            return true;
        }
        return false;
    }

    if (!head_empty_since_.has_value()) {
        return false;
    }
    if (!head_switch_seen_ || head_switch_present_) {
        head_empty_since_.reset();
        return false;
    }
    // While printing, an empty head is the middle of a tool change; a PAUSE waits behind that
    // macro.
    if (!paused) {
        return false;
    }
    if (system_info_.action != AmsAction::IDLE) {
        return false;
    }
    const auto now = std::chrono::steady_clock::now();
    // An eject runs with the backend idle, so only its dispatch time shows it.
    if (now - last_filament_op_dispatch_ < kRunoutOpSuppression) {
        return false;
    }
    if (now - *head_empty_since_ < runout_confirm_delay_locked()) {
        return false;
    }

    // The firmware drops its pointer on a runout, so every record of the seated lane is asked.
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
    system_info_.filament_runout = true;
    show_action_locked();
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
        // AmsState reads this flag on every sync, runout of ours or not.
        system_info_.filament_runout = false;
        return;
    }
    spdlog::info("{} Filament runout cleared ({})", backend_log_tag(), why);
    runout_active_ = false;
    runout_slot_ = -1;
    system_info_.filament_runout = false;
    show_action_locked();
}

bool AmsBackendAd5xIfs::backup_eligible_locked(int slot, int candidate) const {
    if (!valid_slot(slot) || !valid_slot(candidate) || slot == candidate) {
        return false;
    }
    const auto src = static_cast<size_t>(slot);
    if (materials_[src].empty() || colors_[src].empty()) {
        return false; // Nothing to match against; claim nothing.
    }
    const auto idx = static_cast<size_t>(candidate);
    // The firmware's own rule: anything else would print the wrong color.
    return port_presence_[idx] && text_io::equals_ignore_case(materials_[idx], materials_[src]) &&
           text_io::equals_ignore_case(colors_[idx], colors_[src]);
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
    // The firmware never takes a near match, so none is offered with a caveat.
    return backup_eligible_locked(slot_index, backup_slot) ? BackupEligibility::Eligible
                                                           : BackupEligibility::Incompatible;
}

helix::printer::EndlessSpoolCapabilities AmsBackendAd5xIfs::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    EndlessSpoolCapabilities caps;
    if (!has_ifs_vars_) {
        // Z-Mod's ANALOG_PRUTOK (zmod_ifs.py) runs on every head runout and has no setting.
        caps.availability = EndlessSpoolAvailability::Available;
        caps.provider = "zmod";
        caps.enabled = EndlessSpoolEnabled::On;
        caps.editability = EndlessSpoolEditability::ReadOnly;
        caps.restriction = EndlessSpoolRestriction::FirmwareManaged;
        return caps;
    }

    caps.availability = EndlessSpoolAvailability::Available;
    caps.provider = (var_prefix_ == "bambufy") ? "bambufy" : "lessWaste";
    // Unknown stays unknown: "off" would say no swap will happen.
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
    // First, because the printer refuses RESUME until its head switch reads filament.
    detail += lv_tr("Load filament to the toolhead, then tap Resume.");
    detail += " ";

    // Whole sentences: a translator cannot place the verb of a fragment.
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
