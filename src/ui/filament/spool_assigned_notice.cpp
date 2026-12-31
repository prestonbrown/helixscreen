// SPDX-License-Identifier: GPL-3.0-or-later
#include "spool_assigned_notice.h"

#include "ui_ams_edit_overlay.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_error.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/run_after.h"
#include "core/update_queue.h"
#include "external_spool_slot.h"
#include "filament_display_name.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "spool_assign.h"
#include "spool_change.h"
#include "spool_save_queue.h"
#if HELIX_HAS_LABEL_PRINTER
#include "ipp_print_modal.h"
#include "label_printer_settings.h"
#include "label_printer_utils.h"
#endif

#include <spdlog/spdlog.h>

#include <deque>
#include <set>
#include <utility>

namespace helix::ui {

SpoolInfo label_spool(const SlotInfo& lane) {
    SpoolInfo spool;
    spool.id = lane.spoolman_id;
    spool.vendor = lane.brand;
    spool.material = lane.material;
    spool.filament_name = lane.spool_name;
    spool.remaining_weight_g = lane.remaining_weight_g;
    spool.initial_weight_g = lane.total_weight_g;
    return spool;
}

namespace {
/// How long a save's Undo toast stays: long enough to reach from across the
/// printer, as the lane toasts with an action do.
constexpr uint32_t kUndoToastMs = 10000;
} // namespace

#if HELIX_HAS_LABEL_PRINTER
namespace {

/// How long a new spool's toast waits for its label print.
constexpr uint32_t kLabelGraceMs = 1500;

/// The toasts a label print reports with on its own.
void label_outcome_toasts(bool success, const std::string& error) {
    if (success) {
        ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Label printed"), 2000);
    } else {
        spdlog::error("[SpoolAssigned] Print failed: {}", error);
        ToastManager::instance().show(ToastSeverity::ERROR,
                                      helix::friendly_label_printer_error(error).c_str(), 5000);
    }
}

/// The line a new spool's toast adds for its label print.
std::string new_spool_label_note(const helix::LabelOutcomeHold::Outcome& outcome) {
    if (outcome.printed) {
        return lv_tr("Label printed");
    }
    spdlog::error("[SpoolAssigned] New spool's label failed: {}", outcome.error);
    return fmt::format(fmt::runtime(lv_tr("The label didn't print: {}")),
                       helix::friendly_label_printer_error(outcome.error));
}

void show_printing_toast() {
    ToastManager::instance().show(ToastSeverity::INFO, helix::printing_label_message().c_str(),
                                  2000);
}

} // namespace

void fetch_label_record(IMoonrakerAPI& api, const SpoolInfo& lane_spool,
                        std::function<void(const std::optional<SpoolInfo>&)> done) {
    auto answer = [done = std::move(done)](std::optional<SpoolInfo> spool) {
        helix::ui::queue_update("spool_assigned_notice::fetch_label_record",
                                [done, spool = std::move(spool)]() { done(spool); });
    };
    api.spoolman().get_spoolman_spool(
        lane_spool.id,
        [answer, lane_spool](const std::optional<SpoolInfo>& record) {
            answer(record ? *record : lane_spool);
        },
        [answer, id = lane_spool.id](const MoonrakerError& err) {
            spdlog::warn("[SpoolAssigned] No record of spool {} for its label: {}", id,
                         err.message);
            answer(std::nullopt);
        },
        /*silent=*/true);
}

void print_spool_label(IMoonrakerAPI* api, const SpoolInfo& spool_info, bool is_record) {
    auto& settings = helix::LabelPrinterSettingsManager::instance();
    if (!settings.is_configured()) {
        ToastManager::instance().show(ToastSeverity::INFO,
                                      lv_tr("Set up your label printer in Settings"), 3000);
        return;
    }

    if (is_record || spool_info.id <= 0 || !api) {
        if (!helix::maybe_show_ipp_print_modal(spool_info, label_outcome_toasts)) {
            show_printing_toast();
            helix::print_spool_label(spool_info, label_outcome_toasts);
        }
        return;
    }

    // The spools whose records are on the way, so a second tap adds no label.
    static std::set<int> s_waiting;
    if (!s_waiting.insert(spool_info.id).second) {
        return;
    }
    show_printing_toast();
    fetch_label_record(
        *api, spool_info, [id = spool_info.id](const std::optional<SpoolInfo>& record) {
            s_waiting.erase(id);
            if (!record) {
                ToastManager::instance().show(
                    ToastSeverity::WARNING,
                    lv_tr("This spool's details haven't loaded from Spoolman yet. "
                          "Try again."),
                    4000);
            } else if (!helix::maybe_show_ipp_print_modal(*record, label_outcome_toasts)) {
                helix::print_spool_label(*record, label_outcome_toasts);
            }
        });
}

std::shared_ptr<helix::LabelOutcomeHold> print_new_spool_label(const SpoolInfo& spool) {
    // An IPP printer asks for copies and size first: that dialog is the user's
    // own print, and it reports its own outcome.
    if (helix::maybe_show_ipp_print_modal(spool, label_outcome_toasts)) {
        return nullptr;
    }
    auto hold = std::make_shared<helix::LabelOutcomeHold>();
    helix::print_spool_label(
        spool, [hold](bool success, const std::string& error) { hold->settle(success, error); });
    return hold;
}

void report_label_alone(const std::shared_ptr<helix::LabelOutcomeHold>& hold) {
    if (hold) {
        hold->when_settled([](const helix::LabelOutcomeHold::Outcome& outcome) {
            label_outcome_toasts(outcome.printed, outcome.error);
        });
    }
}
#endif

void show_assigned_toast(const AssignedSpool& spool,
                         const std::shared_ptr<helix::LabelOutcomeHold>& hold) {
    const SlotInfo& after = spool.after;
    // Named as the editor's Filament field names it: the spool's own name, else its product.
    const std::string name = helix::compose_filament_label(
        after.brand, after.spool_name.empty() ? after.product_name : after.spool_name,
        after.material, " ");
    const std::string message = spool.place + ": " + name;
    std::string base_detail;
    if (spool.created && after.spoolman_id > 0) {
        base_detail =
            fmt::format(fmt::runtime(lv_tr("Added to Spoolman as #{}")), after.spoolman_id);
    }
    // Print Label, where a label printer is set up and the spool is Spoolman's
    // (a new one already printed its label; this is the reprint).
    bool offer_label = false;
#if HELIX_HAS_LABEL_PRINTER
    offer_label =
        after.spoolman_id > 0 && helix::LabelPrinterSettingsManager::instance().is_configured();
#endif

    // Everything the toast says is captured here: a new spool's toast waits for
    // its label print.
    auto present = [spool, message, base_detail, offer_label](const std::string& label_note) {
        struct Payload {
            AssignedSpool spool;
            /// AmsState::backend_generation() when the save closed: a backend
            /// change since means the slot index may name another printer's lane.
            uint64_t backend_generation = 0;
        };
        // Each toast gets its own payload: toasts stack, and Undo or Print Label on
        // an older one must act on its own lane. Payloads outlive their toasts (a
        // tap's action runs deferred); the oldest go once more are kept than the
        // toast stack can show.
        static std::deque<std::unique_ptr<Payload>> s_payloads;
        constexpr size_t kKeptPayloads = 8;
        s_payloads.push_back(std::make_unique<Payload>(Payload{spool}));
        while (s_payloads.size() > kKeptPayloads) {
            s_payloads.pop_front();
        }
        Payload* payload = s_payloads.back().get();
        payload->backend_generation = AmsState::instance().backend_generation();

        std::string detail = base_detail;
        if (!label_note.empty()) {
            detail = detail.empty() ? label_note : detail + "\n" + label_note;
        }

        helix::ToastAction print_label;
#if HELIX_HAS_LABEL_PRINTER
        if (offer_label) {
            print_label = helix::ToastAction{
                lv_tr("Print Label"),
                [](void* user_data) {
                    const AssignedSpool& kept = static_cast<Payload*>(user_data)->spool;
                    print_spool_label(get_moonraker_api(), kept.label, kept.label_is_record);
                },
                payload};
        }
#else
        (void)offer_label;
#endif
        const char* detail_text = detail.empty() ? nullptr : detail.c_str();
        // A save that rewrote a Spoolman record cannot be undone from the lane
        // alone: putting the lane back would leave it contradicting its spool.
        if (!spool.undoable) {
            if (print_label.callback) {
                ToastManager::instance().show_with_action(
                    ToastSeverity::SUCCESS, message.c_str(), print_label.text, print_label.callback,
                    print_label.user_data, 6000, nullptr, {}, detail_text);
            } else if (detail_text) {
                ToastManager::instance().show_with_detail(ToastSeverity::SUCCESS, message.c_str(),
                                                          detail_text, 6000);
            } else {
                ToastManager::instance().show(ToastSeverity::SUCCESS, message.c_str(), 6000);
            }
            return;
        }
        ToastManager::instance().show_with_action(
            ToastSeverity::SUCCESS, message.c_str(), lv_tr("Undo"),
            [](void* user_data) {
                const auto* kept = static_cast<Payload*>(user_data);
                const AssignedSpool* undo = &kept->spool;
                AmsBackend* backend = AmsState::instance().get_backend();
                if (undo->slot_index == -1) {
                    return;
                }
                const bool target = undo->slot_index == AmsEditOverlay::kSpoolTargetSlot;
                const bool on_lanes =
                    (undo->slot_index != kExternalSpoolSlot && !target) || undo->moved;
                if (on_lanes && (!backend || AmsState::instance().backend_generation() !=
                                                 kept->backend_generation)) {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        lv_tr("Not undone: the printer changed since that save."), 4000);
                    return;
                }
                // Undo puts back what was there only while the lane still holds
                // what this save put in: anything that changed it since wins.
                const SlotInfo now = spool_change::read_place(undo->slot_index, undo->read_target)
                                         .value_or(SlotInfo{});
                // Nor may the spool that comes back sit in another lane by now.
                if (!spool_assign::undo_still_applies(now, undo->after) ||
                    (!target && spool_change::lane_holding_spool(spool_link_of(undo->before),
                                                                 undo->slot_index) >= 0)) {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        lv_tr("Not undone: the lane changed since that save."), 4000);
                    return;
                }
                spdlog::info("[SpoolAssigned] Undo assign on slot {}", undo->slot_index);
                if (undo->moved) {
                    SpoolSaveQueue::instance().undo_assignment(
                        undo->slot_index,
                        [slot = undo->slot_index, before = undo->before, after = undo->after] {
                            if (slot == kExternalSpoolSlot) {
                                AmsState::instance().commit_external_spool_edit(before);
                                return AmsErrorHelper::success();
                            }
                            return AmsState::instance().undo_slot_edit(slot, after, before);
                        },
                        *undo->moved);
                    return;
                }
                if (undo->slot_index == kExternalSpoolSlot) {
                    // The external spool has a commit of its own.
                    AmsState::instance().commit_external_spool_edit(undo->before);
                    return;
                }
                if (target) {
                    if (undo->undo_target) {
                        undo->undo_target();
                    }
                    return;
                }
                const AmsError err = AmsState::instance().undo_slot_edit(undo->slot_index,
                                                                         undo->after, undo->before);
                if (!err.success() && !err.partially_applied) {
                    ToastManager::instance().show(
                        ToastSeverity::WARNING,
                        fmt::format(fmt::runtime(lv_tr("Not undone: {}")), err.user_msg).c_str(),
                        4000);
                }
            },
            payload, kUndoToastMs, nullptr, print_label, detail_text);
    };

#if HELIX_HAS_LABEL_PRINTER
    // A spool this save created printed its label at once: the one toast
    // reports how that went, after the print answers.
    if (hold) {
        hold->when_settled([present](const helix::LabelOutcomeHold::Outcome& outcome) {
            present(new_spool_label_note(outcome));
        });
        // A printer that is slow to answer (a sleeping Bluetooth one takes
        // ~25 s) must not hold back the save's toast and its Undo: past a short
        // grace the toast shows alone and the label reports on its own.
        if (!hold->settled()) {
            helix::run_after_ms(kLabelGraceMs, [hold, present]() {
                if (hold->stop_waiting([](const helix::LabelOutcomeHold::Outcome& outcome) {
                        label_outcome_toasts(outcome.printed, outcome.error);
                    })) {
                    present({});
                }
            });
        }
        return;
    }
#else
    (void)hold;
#endif
    present({});
}

} // namespace helix::ui
