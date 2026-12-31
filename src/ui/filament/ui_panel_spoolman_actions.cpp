// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What My Spools offers on a spool beyond Use: its row menu, scanning, editing and adding. The
// K-Touch image leaves this file out.

#include "ui_ams_edit_overlay.h"
#include "ui_modal.h"
#include "ui_overlay_qr_scanner.h"
#include "ui_panel_spoolman.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_next_spool.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_accounting_controller.h"
#include "filament_display_name.h"
#include "filament_op_execute.h"
#include "format_utils.h"
#include "i_moonraker_api.h"
#include "printer_state.h"
#include "spool_source_spoolman.h"
#include "spoolman_manager.h"
#include "spoolman_types.h"
#if HELIX_HAS_LABEL_PRINTER
#include "ipp_print_modal.h"
#include "label_printer_settings.h"
#include "label_printer_utils.h"
#endif

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <utility>

void SpoolmanPanel::add_spool() {
    if (add_spool_by_hand()) {
        return;
    }
    spdlog::info("[SpoolmanPanel] Add spool clicked: launching wizard");

    // Set completion callback on the wizard to refresh spool list after creation
    auto& wizard = get_global_spool_wizard();
    wizard.set_completion_callback([]() { get_global_spoolman_panel().refresh_spools(); });

    wizard.show(lv_screen_active());
}

bool SpoolmanPanel::add_spool_by_hand() {
    if (!source_ || source_->caps().catalog || !source_->caps().create) {
        return false;
    }
    spdlog::info("[SpoolmanPanel] Add spool clicked: opening the add form");
    // The spool belongs to no lane and no place: the editor saves it with the source's
    // create, and the source's change notice refreshes the list.
    helix::ui::SpoolPlace place;
    place.slot_index = helix::ui::AmsEditOverlay::kSpoolTargetSlot;
    place.label = lv_tr("My Spools");
    place.read = []() { return helix::SlotInfo{}; };
    helix::ui::get_ams_edit_overlay().show_for_place(lv_screen_active(), std::move(place),
                                                     get_moonraker_api(),
                                                     helix::ui::EditorEvent::Entry::New);
    return true;
}

void SpoolmanPanel::open_spool_menu(const SpoolInfo& spool, lv_obj_t* anchor) {
    context_menu_.set_action_callback([this](helix::ui::SpoolmanContextMenu::MenuAction action,
                                             int id) { handle_context_action(action, id); });

    // Show the context menu around the row. Archive is withheld for the
    // active spool — it is feeding the printer.
    helix::SpoolSourceCaps caps = shown_source()->caps();
    std::optional<helix::ui::SpoolmanContextMenu::UseOffer> use;
    if (!choosing_) {
        use = {lv_tr("Use..."), ""};
    } else {
        // Filling a place, Use stands for the active-spool actions.
        caps.active_spool = false;
        if (!row_choice(spool).current) {
            use = {fmt::format(fmt::runtime(lv_tr("Use for {}")), choosing_->place.label),
                   helix::ui::spool_place_refusal(choosing_->place, spool)};
        }
    }
    context_menu_.show_for_spool(lv_screen_active(), spool, anchor, spool.id != active_spool_id_,
                                 currency_, caps, std::move(use));
}

void SpoolmanPanel::handle_scan() {
    covered_by_edit_ = true;
    helix::ui::get_qr_scanner_overlay().show_for_active_spool(
        lv_screen_active(), [tok = object_lifetime_.token()](const SpoolInfo& spool) {
            // The scanner closes itself first; the menu opens once the list is uncovered.
            tok.defer("SpoolmanPanel::scanned",
                      [spool]() { get_global_spoolman_panel().handle_scanned(spool); });
        });
}

void SpoolmanPanel::handle_scanned(const SpoolInfo& spool) {
    if (!is_visible() || !spool_list_) {
        return;
    }
    // A spool the list has not read yet is acted on from the scanner's record.
    if (!find_cached_spool(spool.id)) {
        cached_spools_.push_back(spool);
    }
    open_spool_menu(*find_cached_spool(spool.id), row_for(spool.id));
}

lv_obj_t* SpoolmanPanel::row_for(int spool_id) const {
    lv_obj_t* anchor = spool_list_.get();
    for (uint32_t i = 0; i < lv_obj_get_child_count(spool_list_.get()); ++i) {
        lv_obj_t* row = lv_obj_get_child(spool_list_.get(), static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(row) &&
            static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(row))) == spool_id) {
            anchor = row;
        }
    }
    return anchor;
}

void SpoolmanPanel::ask_where(int spool_id) {
    const SpoolInfo* found = find_cached_spool(spool_id);
    if (!found || !spool_list_) {
        return;
    }
    const SpoolInfo spool = *found;
    std::vector<helix::ui::FilamentSlotPicker::Choice> rows;
    std::vector<std::optional<helix::ui::SpoolPlace>> places; // unset: Next Load
    const auto add = [&](helix::ui::SpoolPlace place) {
        const helix::SlotInfo now = helix::ui::read_spool_place(place);
        std::string note = helix::ui::spool_place_refusal(place, spool);
        const bool refused = !note.empty();
        if (!refused) {
            if (spool.link().any() && helix::spool_link_of(now) == spool.link()) {
                note = lv_tr("here now");
            } else {
                note = helix::compose_filament_label(now.brand, "", now.material);
                if (note.empty()) {
                    note = now.spoolman_id > 0 ? fmt::format("#{}", now.spoolman_id)
                                               : std::string(lv_tr("empty"));
                }
            }
        }
        rows.push_back({place.label, note, refused});
        places.emplace_back(std::move(place));
    };
    if (const helix::AmsBackend* backend = helix::AmsState::instance().get_backend()) {
        const int lanes = backend->get_system_info().total_slots;
        for (int i = 0; i < lanes; ++i) {
            add(helix::ui::lane_place(i));
        }
    }
    add(helix::ui::external_place());
    const helix::INextSpoolAssign* next = helix::ui::next_spool_assign();
    if (next && shown_source()->caps().active_spool) {
        const char* refusal = next->next_spool_refusal();
        rows.push_back({lv_tr("Next Load"), refusal ? lv_tr(refusal) : "", refusal != nullptr});
        places.emplace_back(std::nullopt);
    }

    const uint64_t generation = helix::AmsState::instance().backend_generation();
    if (places.size() == 1) {
        use_in(spool, places.front(), generation);
        return;
    }
    helix::ui::FilamentSlotPicker::Options options;
    options.title = fmt::format(fmt::runtime(lv_tr("Use {} in")), spool.list_name());
    options.highlight_trigger = false;
    options.centered = true;
    options.extra_choices = std::move(rows);
    use_picker_.show(
        lv_screen_active(), row_for(spool_id), {}, helix::ui::FilamentSlotPicker::Selection{},
        [this, tok = lifetime_.token(), spool, places = std::move(places),
         generation](const helix::ui::FilamentSlotPicker::Selection& sel) {
            if (tok.expired() || sel.extra_index < 0 ||
                sel.extra_index >= static_cast<int>(places.size())) {
                return; // L081_OK: a tap runs on the main thread
            }
            use_in(spool, places[static_cast<size_t>(sel.extra_index)], generation);
        },
        options);
}

void SpoolmanPanel::use_in(const SpoolInfo& spool,
                           const std::optional<helix::ui::SpoolPlace>& place, uint64_t generation) {
    if (generation != helix::AmsState::instance().backend_generation()) {
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("Not saved: the printer changed."), 3000);
        return;
    }
    if (place) {
        helix::ui::assign_spool(*place, {spool, {}}, get_moonraker_api(), nullptr);
        return;
    }
    // The record in hand names the spool in the next-load line.
    SpoolmanManager::cache_identity(spool);
    helix::ui::assign_next_load(spool.id);
}

void SpoolmanPanel::handle_context_action(helix::ui::SpoolmanContextMenu::MenuAction action,
                                          int spool_id) {
    using MenuAction = helix::ui::SpoolmanContextMenu::MenuAction;

    switch (action) {
    case MenuAction::USE:
        if (choosing_) {
            use_spool(spool_id);
        } else {
            ask_where(spool_id);
        }
        break;

    case MenuAction::SET_ACTIVE:
        set_active_spool(spool_id);
        break;

    case MenuAction::EDIT:
        show_edit_modal(spool_id);
        break;

#if HELIX_HAS_LABEL_PRINTER
    case MenuAction::PRINT_LABEL:
        print_label_for_spool(spool_id);
        break;
#endif

    case MenuAction::DUPLICATE:
        duplicate_spool(spool_id);
        break;

    case MenuAction::ARCHIVE:
        archive_spool(spool_id);
        break;

    case MenuAction::DELETE:
        delete_spool(spool_id);
        break;

    case MenuAction::CANCELLED:
        spdlog::debug("[{}] Context menu cancelled", get_name());
        break;
    }
}

void SpoolmanPanel::set_active_spool(int spool_id) {
    const SpoolInfo* found = find_cached_spool(spool_id);
    if (!found) {
        spdlog::warn("[{}] Spool {} not found in cache, cannot set active", get_name(), spool_id);
        return;
    }

    std::string name = get_name();
    auto tok = lifetime_.token();
    std::string spool_name = found->display_name();

    // External-spool slot (sentinel -2), identity transferred by the shared
    // helper. The commit is the single authority for spool assignment writes:
    // S1 server set gated on the round-trip, S5 store subset with the
    // emptiness predicate, S6 identity-cache invalidation of the replaced
    // link (prestonbrown/helixscreen#1283).
    helix::SlotInfo slot;
    slot.slot_index = -2;
    slot.global_index = -2;
    apply_spool_to_slot(slot, *found);

    // Where the printer switches the active spool nothing would be sent, so refuse
    // and change nothing.
    if (slot.spoolman_id > 0 &&
        !helix::helix_sets_active_spool_on_edit(helix::AmsState::instance().get_backend(),
                                                /*external_spool=*/true)) {
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("This printer sets the active spool itself"), 3000);
        return;
    }

    helix::AmsState::instance().commit_external_spool_edit(
        slot,
        [this, spool_id, spool_name, name, tok]() {
            // Main-thread-only: AmsState::commit_external_spool_edit marshals
            // on_committed through queue_update before invoking it.
            if (tok.expired())
                return; // L081_OK: see comment above
            spdlog::info("[{}] Set active spool to {}", name, spool_id);

            active_spool_id_ = spool_id;
            preserve_scroll_ = true;
            populate_spool_list();

            std::string msg = std::string(lv_tr("Active")) + ": " + spool_name;
            ToastManager::instance().show(ToastSeverity::SUCCESS, msg.c_str(), 2000);
        },
        [name, spool_id, tok](const MoonrakerError& err) {
            // Main-thread-only: on_error is marshalled through queue_update
            // by commit_external_spool_edit before invocation.
            if (tok.expired())
                return; // L081_OK: see comment above
            spdlog::error("[{}] Failed to set active spool {}: {}", name, spool_id, err.message);
            ToastManager::instance().show(ToastSeverity::ERROR, lv_tr("Failed to set active spool"),
                                          3000);
        });
}

// Edit Spool Modal

void SpoolmanPanel::show_edit_modal(int spool_id) {
    const SpoolInfo* spool = find_cached_spool(spool_id);
    if (!spool) {
        spdlog::warn("[{}] Cannot edit - spool {} not in cache", get_name(), spool_id);
        return;
    }

    // A saved edit closes the panel, and the list reloads when it is uncovered. A save
    // that answers after the editor was discarded finds the list already showing: it
    // reloads then. The editor covering the list ends lifetime_, so the object's token.
    edit_panel_.set_completion_callback([this, tok = object_lifetime_.token()](bool saved) {
        if (!saved) {
            return;
        }
        tok.defer("SpoolmanPanel::edit_saved_late", [this]() {
            if (!covered_by_edit_ && is_visible()) {
                preserve_scroll_ = true;
                load_spools(/*quiet=*/true);
            }
        });
    });

    covered_by_edit_ = true;
    if (!edit_panel_.show_for_source(lv_screen_active(), *spool, shown_source())) {
        covered_by_edit_ = false;
    }
}

// Delete Spool

void SpoolmanPanel::duplicate_spool(int spool_id) {
    helix::IMoonrakerAPI* api = get_moonraker_api();
    if (!api) {
        spdlog::warn("[{}] No API, cannot duplicate spool", get_name());
        return;
    }

    const SpoolInfo* spool = find_cached_spool(spool_id);
    if (!spool) {
        spdlog::warn("[{}] Spool {} not found in cache", get_name(), spool_id);
        return;
    }

    // Build create payload: same filament, full weight, blank lot/notes
    nlohmann::json body;
    body["filament_id"] = spool->filament_id;
    if (spool->initial_weight_g > 0) {
        body["remaining_weight"] = spool->initial_weight_g;
    }
    if (spool->spool_weight_g > 0) {
        body["spool_weight"] = spool->spool_weight_g;
    }

    std::string display = spool->display_name();
    auto token = lifetime_.token();

    api->spoolman().create_spoolman_spool(
        body,
        [token, display](const SpoolInfo& created) {
            spdlog::info("[Spoolman] Duplicated '{}' as spool #{}", display, created.id);
            helix::ui::queue_update("SpoolmanPanel::duplicate_spool", [token, created]() {
                std::string msg =
                    std::string(lv_tr("Duplicated")) + ": #" + std::to_string(created.id);
                ToastManager::instance().show(ToastSeverity::SUCCESS, msg.c_str(), 3000);
                if (token.expired())
                    return;
                auto& panel = get_global_spoolman_panel();
                panel.preserve_scroll_ = true;
                panel.refresh_spools();
            });
        },
        [display](const MoonrakerError& err) {
            spdlog::error("[Spoolman] Failed to duplicate '{}': {}", display, err.message);
            helix::ui::queue_update("SpoolmanPanel::duplicate_spool", []() {
                ToastManager::instance().show(ToastSeverity::ERROR,
                                              lv_tr("Failed to duplicate spool"), 3000);
            });
        });
}

std::string SpoolmanPanel::confirmation_spool_desc(int spool_id) const {
    const SpoolInfo* spool = find_cached_spool(spool_id);
    if (spool) {
        return spool->display_name() + " (#" + std::to_string(spool_id) + ")";
    }
    return std::string(lv_tr("Spool #")) + std::to_string(spool_id);
}

void SpoolmanPanel::archive_spool(int spool_id) {
    const std::shared_ptr<helix::ISpoolSource> source = shown_source();
    std::string message = confirmation_spool_desc(spool_id) + "\n";
    message += source->caps().server ? lv_tr("It can be un-archived in Spoolman's web UI.")
                                     : lv_tr("It will be hidden from this list.");

    // Reversible (unlike delete), so Info severity. Dismissal = no action, and
    // there is no caller state to clean up, so no cancel/dismiss callbacks.
    helix::ui::modal_confirm(
        lv_tr("Archive Spool?"), message.c_str(), ModalSeverity::Info, lv_tr("Archive"),
        [spool_id, source] {
            spdlog::info("[Spoolman] Confirmed archive of spool {}", spool_id);
            source->archive(
                spool_id,
                [spool_id]() {
                    spdlog::info("[Spoolman] Spool {} archived successfully", spool_id);
                    helix::ui::queue_update("SpoolmanPanel::archive_spool", [spool_id]() {
                        ToastManager::instance().show(ToastSeverity::SUCCESS,
                                                      lv_tr("Spool archived"), 2000);
                        auto& panel = get_global_spoolman_panel();
                        panel.preserve_scroll_ = true;
                        panel.refresh_spools();
                    });
                },
                [spool_id](const std::string& message) {
                    spdlog::error("[Spoolman] Failed to archive spool {}: {}", spool_id, message);
                    helix::ui::queue_update("SpoolmanPanel::archive_spool", []() {
                        ToastManager::instance().show(ToastSeverity::ERROR,
                                                      lv_tr("Failed to archive spool"), 3000);
                    });
                });
        });
}

void SpoolmanPanel::delete_spool(int spool_id) {
    const std::shared_ptr<helix::ISpoolSource> source = shown_source();
    std::string message =
        confirmation_spool_desc(spool_id) + "\n" + lv_tr("This cannot be undone.");

    helix::ui::modal_confirm(
        lv_tr("Delete Spool?"), message.c_str(), ModalSeverity::Warning, lv_tr("Delete"),
        [spool_id, source] {
            spdlog::info("[Spoolman] Confirmed delete of spool {}", spool_id);
            source->remove(
                spool_id,
                [spool_id]() {
                    spdlog::info("[Spoolman] Spool {} deleted successfully", spool_id);
                    helix::ui::queue_update("SpoolmanPanel::delete_spool", [spool_id]() {
                        ToastManager::instance().show(ToastSeverity::SUCCESS,
                                                      lv_tr("Spool deleted"), 2000);
                        auto& panel = get_global_spoolman_panel();
                        panel.preserve_scroll_ = true;
                        panel.refresh_spools();
                    });
                },
                [spool_id](const std::string& message) {
                    spdlog::error("[Spoolman] Failed to delete spool {}: {}", spool_id, message);
                    helix::ui::queue_update("SpoolmanPanel::delete_spool", []() {
                        ToastManager::instance().show(ToastSeverity::ERROR,
                                                      lv_tr("Failed to delete spool"), 3000);
                    });
                });
        });
}

#if HELIX_HAS_LABEL_PRINTER
void SpoolmanPanel::print_label_for_spool(int spool_id) {
    auto& settings = helix::LabelPrinterSettingsManager::instance();

    if (!settings.is_configured()) {
        ToastManager::instance().show(ToastSeverity::INFO,
                                      lv_tr("Set up your label printer in Settings"), 3000);
        return;
    }

    const SpoolInfo* spool = find_cached_spool(spool_id);
    if (!spool) {
        spdlog::warn("[{}] Cannot print label: spool {} not found", get_name(), spool_id);
        return;
    }

    auto print_cb = [](bool success, const std::string& error) {
        if (success) {
            ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Label printed"), 2000);
        } else {
            spdlog::error("[SpoolmanPanel] Print failed: {}", error);
            ToastManager::instance().show(ToastSeverity::ERROR,
                                          helix::friendly_label_printer_error(error).c_str(), 5000);
        }
    };

    if (!helix::maybe_show_ipp_print_modal(*spool, print_cb)) {
        ToastManager::instance().show(ToastSeverity::INFO, helix::printing_label_message().c_str(),
                                      2000);
        helix::print_spool_label(*spool, print_cb);
    }
}
#endif
