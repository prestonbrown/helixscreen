// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Spoolman links shared with the Extended Firmware's SpoolLink, which keeps one spool id per head
// (docs/devel/FILAMENT_BACKEND_SNAPMAKER_U1.md, Active Spool and SpoolLink).

#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix {

std::string AmsBackendSnapmaker::link_spool_gcode(int head, int spool_id) {
    return fmt::format("SET_SPOOL_ID CHANNEL={} SPOOL_ID={}", head, spool_id);
}

void AmsBackendSnapmaker::apply_task_spool_ids_locked(const snapmaker::PrintTaskConfigDelta& ptc,
                                                      FrameEffects& fx) {
    if (!spoollink_) {
        return;
    }
    for (size_t i = 0; i < task_spool_id_.size(); ++i) {
        if (!ptc.filament_spool_id[i]) {
            continue;
        }
        const int id = *ptc.filament_spool_id[i];
        if (spool_edit_[i] && spool_edit_[i]->wanted == id) {
            spool_edit_[i].reset();
        }
        if (task_spool_id_[i] == id) {
            continue;
        }
        // The first reading is no change: which head took the spool last is unknown.
        if (task_spool_id_[i]) {
            spool_id_change_[i] = ++spool_id_changes_;
        }
        task_spool_id_[i] = id;
        fx.changed = true;
    }
}

int AmsBackendSnapmaker::record_spool_locked(int head) const {
    const auto it = overrides_.find(head);
    return it == overrides_.end() ? 0 : it->second.spoolman_id;
}

bool AmsBackendSnapmaker::spool_edit_out_locked(int head) const {
    const auto& edit = spool_edit_[static_cast<size_t>(head)];
    return edit && std::chrono::steady_clock::now() < edit->deadline;
}

int AmsBackendSnapmaker::firmware_spool_head_locked(int spool_id) const {
    int best = -1;
    for (int head = 0; head < kNumTools; ++head) {
        const auto idx = static_cast<size_t>(head);
        // A head whose edit is out is on its way to another spool.
        if (task_spool_id_[idx] != spool_id || spool_edit_out_locked(head)) {
            continue;
        }
        if (best < 0) {
            best = head;
            continue;
        }
        const auto best_change = spool_id_change_[static_cast<size_t>(best)];
        if (spool_id_change_[idx] > best_change ||
            (spool_id_change_[idx] == best_change && record_spool_locked(best) != spool_id &&
             record_spool_locked(head) == spool_id)) {
            best = head;
        }
    }
    return best;
}

std::optional<int> AmsBackendSnapmaker::firmware_spool_to_link(int slot_index) const {
    if (slot_index < 0 || slot_index >= kNumTools || !lane_records_ready()) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const int id = task_spool_id_[static_cast<size_t>(slot_index)].value_or(0);
    if (id <= 0 || id == record_spool_locked(slot_index) || spool_edit_out_locked(slot_index) ||
        firmware_spool_head_locked(id) != slot_index) {
        return std::nullopt;
    }
    // The firmware drops the id a moment after the filament leaves, and the spool must not come
    // back to a lane that was just emptied.
    const SlotInfo* slot = system_info_.get_slot_global(slot_index);
    if (!slot || !slot_status_reports_filament(slot->status).value_or(false)) {
        return std::nullopt;
    }
    return id;
}

void AmsBackendSnapmaker::release_moved_spools_locked(FrameEffects& fx) {
    for (int head = 0; head < kNumTools; ++head) {
        const int linked = record_spool_locked(head);
        if (linked <= 0 || spool_edit_out_locked(head)) {
            continue;
        }
        const int holder = firmware_spool_head_locked(linked);
        SlotInfo* slot = system_info_.units[0].get_slot(head);
        if (holder < 0 || holder == head || !slot) {
            continue;
        }
        spdlog::info("{} head {} lets go of spool {}: the firmware names it on head {}",
                     backend_log_tag(), head, linked, holder);
        clear_override_locked(head, slot);
        after_override_cleared_locked(head, *slot);
        fx.changed = true;
    }
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
