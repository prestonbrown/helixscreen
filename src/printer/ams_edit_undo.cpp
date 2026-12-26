// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_edit_undo.h"

#include <algorithm>
#include <tuple>
#include <utility>

namespace helix {

namespace {

/// Every field of @p state that still reads as in @p base goes to @p onto's.
template <class Fields>
void move_unchanged_fields(Fields state, const Fields& base, const Fields& onto) {
    std::apply(
        [&](auto&... field) {
            std::apply(
                [&](const auto&... was) {
                    std::apply(
                        [&](const auto&... to) {
                            ((field == was ? void(field = to) : void()), ...);
                        },
                        onto);
                },
                base);
        },
        state);
}

/// What a user's edit states in a lane's record.
auto edited_record_fields(helix::ams::FilamentSlotOverride& o) {
    return std::tie(o.brand, o.spool_name, o.spoolman_id, o.spoolman_filament_id,
                    o.spoolman_vendor_id, o.local_spool_id, o.spoolman_orca_filament_id,
                    o.remaining_weight_g, o.total_weight_g, o.pressure_advance,
                    o.pressure_advance_nozzle_mm, o.pressure_advance_source, o.color_rgb,
                    o.color_set, o.multi_color_hexes, o.color_mode, o.colors_stated, o.translucent,
                    o.color_name, o.material, o.catalog_id, o.product_name, o.bed_temp,
                    o.nozzle_temp, o.spool_link_adopted, o.firmware_copy, o.cleared_over);
}

/// What a lane weighing @p before_g goes back to when an edit to @p edited_g is refused and a
/// print has metered it down to @p live_g since: less what was used.
float undone_weight(float before_g, float edited_g, float live_g) {
    if (before_g < 0.0f || edited_g < 0.0f || live_g < 0.0f || live_g >= edited_g) {
        return before_g;
    }
    return std::max(0.0f, before_g - (edited_g - live_g));
}

} // namespace

std::shared_ptr<EditUndo> EditUndoLog::begin(int slot_index, EditedLane before,
                                             float edited_weight_g) {
    auto undo = std::make_shared<EditUndo>();
    undo->slot_index = slot_index;
    std::vector<Edit>& edits = edits_[slot_index];
    edits.erase(edits.begin(), std::find_if(edits.begin(), edits.end(),
                                            [](const Edit& e) { return !e.answer.expired(); }));
    edits.push_back({undo, std::move(before), edited_weight_g});
    return undo;
}

void EditUndoLog::Refused::take_off(SlotInfo& shown,
                                    std::optional<helix::ams::FilamentSlotOverride>& record) const {
    const EditedLane& before = edit_.before;
    const float weight = reweighed_
                             ? shown.remaining_weight_g
                             : undone_weight(before.shown.remaining_weight_g, edit_.edited_weight_g,
                                             shown.remaining_weight_g);
    if (!next_) {
        shown.assign_filament_fields(before.shown);
        record = before.record;
    } else {
        SlotInfo base = next_->shown;
        SlotInfo onto = before.shown;
        move_unchanged_fields(SlotInfo::filament_fields(shown), SlotInfo::filament_fields(base),
                              SlotInfo::filament_fields(onto));
        // A later edit that cleared the record leaves none to put fields back in.
        if (record || !next_->record) {
            const helix::ams::FilamentSlotOverride none;
            auto merged = record.value_or(none);
            auto record_base = next_->record.value_or(none);
            auto record_onto = before.record.value_or(none);
            move_unchanged_fields(edited_record_fields(merged), edited_record_fields(record_base),
                                  edited_record_fields(record_onto));
            auto unset = none;
            if (edited_record_fields(merged) == edited_record_fields(unset)) {
                record.reset();
            } else {
                record = std::move(merged);
            }
        }
    }
    shown.remaining_weight_g = weight;
    if (weight != before.shown.remaining_weight_g && record && record->remaining_weight_g >= 0.0f) {
        record->remaining_weight_g = weight;
    }
}

std::optional<EditUndoLog::Refused> EditUndoLog::refuse(const std::shared_ptr<EditUndo>& undo) {
    std::vector<Edit>& edits = edits_[undo->slot_index];
    auto it = std::find_if(edits.begin(), edits.end(),
                           [&undo](const Edit& e) { return e.answer.lock() == undo; });
    if (it == edits.end()) {
        return std::nullopt;
    }
    Refused refused;
    refused.edit_ = std::move(*it);
    it = edits.erase(it);
    if (it != edits.end()) {
        refused.next_ = it->before;
    }
    std::shared_ptr<EditUndo> unanswered;
    for (; it != edits.end(); ++it) {
        EditedLane& lane = it->before;
        const bool states_weight = lane.shown.remaining_weight_g != it->edited_weight_g;
        refused.take_off(lane.shown, lane.record);
        if (!lane.spoolman) {
            lane.spoolman = refused.before().spoolman;
        }
        refused.reweighed_ = refused.reweighed_ || states_weight;
        if (!unanswered) {
            unanswered = it->answer.lock();
        }
    }
    if (unanswered) {
        if (undo->also_undo) {
            unanswered->also_undo = undo->also_undo;
        }
        return std::nullopt;
    }
    return refused;
}

void EditUndoLog::spool_replaced(int slot_index, const helix::ams::KeptOnClear& kept,
                                 const std::optional<helix::ams::FilamentSlotOverride>& record) {
    const auto edits = edits_.find(slot_index);
    if (edits == edits_.end()) {
        return;
    }
    for (Edit& edit : edits->second) {
        helix::ams::blank_slot_filament(edit.before.shown, kept);
        edit.before.record = record;
        edit.before.spoolman.reset();
    }
}

bool EditUndoLog::answer_out(int slot_index) const {
    const auto edits = edits_.find(slot_index);
    return edits != edits_.end() &&
           std::any_of(edits->second.begin(), edits->second.end(),
                       [](const Edit& edit) { return !edit.answer.expired(); });
}

} // namespace helix
