// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Spoolman links shared with the Extended Firmware's SpoolLink, which keeps one spool id per head
// (docs/devel/FILAMENT_BACKEND_SNAPMAKER_U1.md, Active Spool and SpoolLink).

#if HELIX_HAS_SNAPMAKER

#include "ams_backend_snapmaker.h"
#include "ams_lane_nouns.h"
#include "core/text_io.h"
#include "display_numbering.h"
#include "i_moonraker_api.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix {

std::string AmsBackendSnapmaker::link_spool_gcode(int head, int spool_id) {
    return fmt::format("SET_SPOOL_ID CHANNEL={} SPOOL_ID={}", head, spool_id);
}

std::string AmsBackendSnapmaker::head_spool_gcode(int head, int spool_id) {
    return fmt::format("SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER={} FILAMENT_SPOOL_ID={} FORCE=1",
                       head, spool_id);
}

bool AmsBackendSnapmaker::link_leaves_card_alone_locked(int head, int spool_id) const {
    const auto idx = static_cast<size_t>(head);
    return !tag_has_card_[idx].value_or(true) || card_spool_[idx] == spool_id;
}

std::optional<AmsBackendSnapmaker::RecordWrite>
AmsBackendSnapmaker::plan_link_past_card_locked(int head, const SlotInfo& info) const {
    const auto idx = static_cast<size_t>(head);
    const bool stands = task_type_[idx] && task_color_[idx] &&
                        helix::text_io::equals_ignore_case(*task_type_[idx], info.material) &&
                        *task_color_[idx] == (info.color_rgb & 0xFFFFFFu);
    if (stands || info.material.empty() || !IMoonrakerAPI::is_safe_material_param(info.material)) {
        return std::nullopt;
    }
    return RecordWrite{/*force=*/true, RecordLines::Both, kept_subtype_locked(head, info),
                       info.spoolman_id};
}

std::optional<EditFollowUp> AmsBackendSnapmaker::edit_follow_up(int slot_index,
                                                                const SlotInfo& before,
                                                                const SlotInfo& after) const {
    if (slot_index < 0 || slot_index >= kNumTools || after.spoolman_id <= 0 ||
        after.spoolman_id == before.spoolman_id) {
        return std::nullopt;
    }
    int tied_to = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto idx = static_cast<size_t>(slot_index);
        if (card_linked_past_[idx].empty() || card_linked_past_[idx] != card_uid_[idx] ||
            card_spool_[idx] == after.spoolman_id ||
            record_spool_locked(slot_index) != after.spoolman_id) {
            return std::nullopt;
        }
        tied_to = card_spool_[idx];
    }
    const std::string lane =
        helix::ui::active_tool_lane_label(helix::lane_noun_for(*this, slot_index), slot_index);
    EditFollowUp offer;
    offer.title = lv_tr("Remember this tag?");
    offer.message =
        tied_to > 0
            ? fmt::format(fmt::runtime(lv_tr("The tag on {} belongs to Spoolman spool #{}. Move "
                                             "it to spool #{}? If not, the printer goes back to "
                                             "the old spool the next time it reads the tag.")),
                          lane, tied_to, after.spoolman_id)
            : fmt::format(fmt::runtime(lv_tr("Link the tag on {} to Spoolman spool #{}? The "
                                             "printer then knows the spool when it reads the "
                                             "tag.")),
                          lane, after.spoolman_id);
    offer.confirm_label = lv_tr("Remember");
    return offer;
}

AmsError AmsBackendSnapmaker::run_edit_follow_up(int slot_index, const SlotInfo& before,
                                                 const SlotInfo& after) {
    // Asked again: the spool or its card may have left while the dialog was up.
    if (!edit_follow_up(slot_index, before, after)) {
        return AmsError(AmsResult::WRONG_STATE, "the card or the link changed",
                        lv_tr("The tag was not remembered: the spool changed"));
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        card_linked_past_[static_cast<size_t>(slot_index)].clear();
    }
    return execute_gcode(link_spool_gcode(slot_index, after.spoolman_id));
}

void AmsBackendSnapmaker::apply_task_spool_ids_locked(const snapmaker::PrintTaskConfigDelta& ptc,
                                                      FrameEffects& fx) {
    if (!spoollink_) {
        return;
    }
    for (size_t i = 0; i < task_spool_id_.size(); ++i) {
        const int id = ptc.filament_spool_id[i].value_or(task_spool_id_[i].value_or(0));
        if ((ptc.filament_spool_id[i] || ptc.filament_official[i]) && id > 0 &&
            task_official_[i].value_or(false) && !card_uid_[i].empty()) {
            card_spool_[i] = id;
        }
        if (!ptc.filament_spool_id[i]) {
            continue;
        }
        if (spool_edit_[i] && spool_edit_[i]->wanted == id) {
            spool_edit_[i].reset();
        } else if (id == 0) {
            // Someone else's unlink takes the card off the spool as well.
            card_spool_[i] = 0;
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
    // Another writer's record would refuse the link, and be offered it again.
    if (override_store_ && override_store_->written_by_another(slot_index)) {
        return std::nullopt;
    }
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
        if (linked <= 0 || spool_edit_out_locked(head) || edit_answer_out_locked(head) ||
            (override_store_ && override_store_->written_by_another(head))) {
            continue;
        }
        const int holder = firmware_spool_head_locked(linked);
        SlotInfo* slot = system_info_.units[0].get_slot(head);
        if (holder < 0 || holder == head || !slot) {
            continue;
        }
        spdlog::info("{} head {} lets go of spool {}: the firmware names it on head {}",
                     backend_log_tag(), head, linked, holder);
        clear_override_locked(head, slot, helix::ams::WriteCause::Reading);
        after_override_cleared_locked(head, *slot);
        fx.changed = true;
    }
}

} // namespace helix

#endif // HELIX_HAS_SNAPMAKER
