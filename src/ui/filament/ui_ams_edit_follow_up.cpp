// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_edit_follow_up.h"

#include "ui_error_reporting.h"
#include "ui_modal.h"

#include "ams_backend.h"
#include "ams_edit_follow_up.h"
#include "ams_lane_nouns.h"
#include "ams_state.h"
#include "display_numbering.h"
#include "lvgl.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {

/// Asks whether the tag on a lane moves to the spool the user just picked. Its
/// answer is the tag's alone: a backend whose lanes carry no tag pairings has
/// no such question, so the backend's own follow-up never meets this one.
bool offer_tag_move(int slot_index, const SlotInfo& after) {
    AmsState& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    const auto from = after.spoolman_id > 0 && backend != nullptr
                          ? ams.tag_move_question(slot_index, after.spoolman_id)
                          : std::nullopt;
    if (!from) {
        return false;
    }
    const std::string lane =
        active_tool_lane_label(lane_noun_for(*backend, slot_index), slot_index);
    const std::string message = fmt::format(
        fmt::runtime(lv_tr("The tag on {} belongs to spool #{}. Move it to spool #{}?")), lane,
        *from, after.spoolman_id);
    spdlog::info("[AmsEditFollowUp] Asking to move the tag on slot {} from spool {} to {}",
                 slot_index, *from, after.spoolman_id);
    ConfirmOptions options;
    options.cancel_text = lv_tr("Not now");
    modal_confirm(
        lv_tr("Move this tag?"), message.c_str(), ModalSeverity::Info, lv_tr("Move"),
        [slot_index, spool = after.spoolman_id]() {
            if (!AmsState::instance().confirm_tag_move(slot_index, spool)) {
                notify_ams_error(AmsError(AmsResult::WRONG_STATE, "the tag or the spool changed",
                                          lv_tr("The tag was not moved: the spool or the tag "
                                                "changed")));
            }
        },
        options);
    return true;
}

} // namespace

void offer_edit_follow_up(int slot_index, const SlotInfo& before, const SlotInfo& after) {
    if (offer_tag_move(slot_index, after)) {
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend();
    const auto* follow_up = backend != nullptr ? backend->as<IEditFollowUp>() : nullptr;
    if (!follow_up) {
        return;
    }
    const auto offer = follow_up->edit_follow_up(slot_index, before, after);
    if (!offer) {
        return;
    }
    spdlog::info("[AmsEditFollowUp] Offering '{}' for slot {}", offer->title, slot_index);
    ConfirmOptions options;
    options.cancel_text = lv_tr("Not now");
    modal_confirm(
        offer->title.c_str(), offer->message.c_str(), ModalSeverity::Info,
        offer->confirm_label.c_str(),
        [slot_index, before, after]() {
            // Re-fetched: the backend can be replaced while the dialog is up.
            AmsBackend* current = AmsState::instance().get_backend();
            auto* runner = current != nullptr ? current->as<IEditFollowUp>() : nullptr;
            if (!runner) {
                return;
            }
            const AmsError err = runner->run_edit_follow_up(slot_index, before, after);
            if (!err.success()) {
                notify_ams_error(err);
            }
        },
        options);
}

} // namespace helix::ui
