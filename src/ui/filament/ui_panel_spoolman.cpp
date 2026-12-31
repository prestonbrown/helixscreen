// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_spoolman.h"

#include "ui_ams_edit_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_overlay_qr_scanner.h"
#include "ui_panel_common.h"
#include "ui_spool_canvas.h"
#include "ui_spoolman_overlay.h"
#include "ui_toast_manager.h"

#include "ams_state.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "system/subject_registry.h"
#include "ui/ui_widget_helpers.h"
#if HELIX_HAS_LABEL_PRINTER
#include "ipp_print_modal.h"
#include "label_printer_settings.h"
#include "label_printer_utils.h"
#endif
#include "filament_accounting_controller.h"
#include "filament_op_execute.h"
#include "format_utils.h"
#include "i18n_plural.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "printer_state.h"
#include "spool_source_registry.h"
#include "spool_source_spoolman.h"
#include "spoolman_manager.h"
#include "spoolman_types.h" // apply_spool_to_slot
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <utility>

// Constructor

SpoolmanPanel::SpoolmanPanel()
    : search_debounce_([this](const std::string&) { populate_spool_list(); }) {}

SpoolmanPanel::~SpoolmanPanel() {
    deinit_subjects();
}

// Subject Initialization

void SpoolmanPanel::init_subjects() {
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(panel_state_subject_,
                               static_cast<int32_t>(SpoolmanPanelState::LOADING),
                               "spoolman_panel_state", subjects_);

        UI_MANAGED_SUBJECT_INT(can_add_subject_, 1, "spoolman_panel_can_add", subjects_);
        UI_MANAGED_SUBJECT_INT(has_server_subject_, 1, "spoolman_panel_has_server", subjects_);
        UI_MANAGED_SUBJECT_INT(location_filter_shown_subject_, 0, "spoolman_location_filter_shown",
                               subjects_);
    });
}

void SpoolmanPanel::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }
    subjects_.deinit_all();
    subjects_initialized_ = false;
    spdlog::debug("[SpoolmanPanel] Subjects deinitialized");
}

// Callback Registration

void SpoolmanPanel::register_callbacks() {
    register_xml_callbacks({
        {"on_spoolman_spool_row_clicked",
         [](lv_event_t* e) {
             lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
             get_global_spoolman_panel().handle_spool_clicked(target);
         }},
        {"on_spoolman_settings_header_clicked",
         [](lv_event_t*) { helix::ui::open_spoolman_settings(lv_screen_active()); }},
        {"on_spoolman_refresh_clicked",
         [](lv_event_t*) {
             spdlog::debug("[Spoolman] Refresh clicked");
             get_global_spoolman_panel().refresh_spools();
         }},
        {"on_spoolman_scan_clicked",
         [](lv_event_t*) { get_global_spoolman_panel().handle_scan(); }},
        {"on_spoolman_retry_clicked",
         [](lv_event_t*) { get_global_spoolman_panel().refresh_spools(); }},
        {"on_spoolman_add_spool_clicked",
         [](lv_event_t*) {
             auto& panel = get_global_spoolman_panel();
             if (panel.add_spool_by_hand()) {
                 return;
             }
             spdlog::info("[SpoolmanPanel] Add spool clicked — launching wizard");

             // Set completion callback on the wizard to refresh spool list after creation
             auto& wizard = get_global_spool_wizard();
             wizard.set_completion_callback([]() { get_global_spoolman_panel().refresh_spools(); });

             wizard.show(lv_screen_active());
         }},
        {"on_spoolman_search_changed",
         [](lv_event_t* e) {
             lv_obj_t* textarea = static_cast<lv_obj_t*>(lv_event_get_target(e));
             if (!textarea) {
                 return;
             }

             auto& panel = get_global_spoolman_panel();

             const char* text = lv_textarea_get_text(textarea);
             panel.search_query_ = text ? text : "";

             // Debounced: empty applies immediately, anything else waits out the delay.
             panel.search_debounce_.schedule(panel.search_query_);
         }},
        {"on_spoolman_search_clear",
         [](lv_event_t*) {
             // The clear button's lv_textarea_set_text("") already fired value_changed,
             // whose immediate empty-filter apply repopulated once. Applying again here
             // would double the rebuild, so this only drops a straggling trigger.
             get_global_spoolman_panel().search_debounce_.cancel();
         }},
        {"on_spoolman_location_filter_changed",
         [](lv_event_t* e) {
             lv_obj_t* dropdown = static_cast<lv_obj_t*>(lv_event_get_target(e));
             if (!dropdown) {
                 return;
             }

             auto& panel = get_global_spoolman_panel();

             // Guard: if we're programmatically updating the dropdown, ignore the event
             if (panel.updating_location_dropdown_) {
                 return;
             }

             uint32_t selected = lv_dropdown_get_selected(dropdown);
             if (selected == 0) {
                 // "All" selected
                 panel.selected_location_.clear();
             } else {
                 char buf[128];
                 lv_dropdown_get_selected_str(dropdown, buf, sizeof(buf));
                 panel.selected_location_ = buf;
             }

             spdlog::debug("[Spoolman] Location filter: '{}'", panel.selected_location_);
             panel.populate_spool_list();
         }},
    });
}

// Create

lv_obj_t* SpoolmanPanel::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    spool_list_ = helix::ui::find_required(overlay_root_, "spool_list", get_name());
    if (!spool_list_) {
        return nullptr;
    }

    // Setup virtualized list view
    list_view_.setup(spool_list_);

    // Add scroll handler for virtualization
    lv_obj_add_event_cb(spool_list_, on_scroll, LV_EVENT_SCROLL, this);

    search_box_ = helix::ui::find_required(overlay_root_, "search_box", get_name());

    spdlog::debug("[{}] Overlay created successfully", get_name());
    return overlay_root_;
}

// Lifecycle Hooks

void SpoolmanPanel::before_show() {
    // Each open starts unfiltered; an editor closing over the list leaves it as it was.
    search_query_.clear();
    selected_location_.clear();
    if (search_box_) {
        lv_textarea_set_text(search_box_, "");
    }
    fresh_open_ = true;
    covered_by_edit_ = false;
}

void SpoolmanPanel::on_activate() {
    // Call base class first
    OverlayBase::on_activate();

    spdlog::debug("[{}] on_activate()", get_name());
    covered_by_edit_ = false;

    if (std::exchange(fresh_open_, false)) {
        refresh_spools();
    } else {
        // Uncovered (an edit saved, a print ended): the same list again, reloaded where it
        // stands, under the same filters.
        preserve_scroll_ = true;
        load_spools(/*quiet=*/true);
    }

    // A reconnect starts the registry's session again with a source of its own.
    helix::set_registry_session_listener([this, tok = lifetime_.token()] {
        // Deferred through the token: a panel destroyed while open never took this back.
        tok.defer("SpoolmanPanel::registry_session", [this]() {
            const std::shared_ptr<helix::ISpoolSource> now = helix::current_spool_source();
            if (now != source_ && now == helix::registry_spool_source()) {
                preserve_scroll_ = true;
                load_spools(/*quiet=*/true);
            }
        });
    });

    // Start Spoolman polling for weight updates
    SpoolmanManager::instance().start_spoolman_polling();
}

void SpoolmanPanel::on_ui_destroyed() {
    helix::set_registry_session_listener({});
    spool_list_ = nullptr;
    search_box_ = nullptr;
    list_view_.cleanup();
}

void SpoolmanPanel::on_deactivating(DeactivateReason reason) {
    SpoolmanManager::instance().stop_spoolman_polling();
    helix::set_registry_session_listener({});
    // Under the editor, or a view that opened by itself, the list will be handed back: the
    // rows stay put under it.
    if (reason == DeactivateReason::Suspended ||
        (covered_by_edit_ && reason == DeactivateReason::NavigateAway)) {
        return;
    }
    if (source_) {
        source_->set_on_change({});
        // The printer may change before the panel opens again.
        source_.reset();
    }

    search_debounce_.cancel();

    // Reset visible state but keep pool intact for reactivation
    list_view_.reset();

    spdlog::debug("[{}] on_deactivating()", get_name());
}

// Data Loading

void SpoolmanPanel::refresh_spools() {
    load_spools(/*quiet=*/false);
}

std::shared_ptr<helix::ISpoolSource> SpoolmanPanel::shown_source() {
    return source_ ? source_ : select_source();
}

std::shared_ptr<helix::ISpoolSource> SpoolmanPanel::select_source() {
    // The panel opens only while a source is selected; one that went away mid-session
    // answers as the panel always did, from Spoolman.
    std::shared_ptr<helix::ISpoolSource> selected = helix::current_spool_source();
    if (!selected) {
        selected = std::make_shared<helix::SpoolmanSpoolSource>();
    }
    // Selecting the same source again leaves the panel listening to it.
    if (source_ && source_ != selected) {
        source_->set_on_change({});
    }
    source_ = std::move(selected);
    const helix::SpoolSourceCaps& caps = source_->caps();
    lv_subject_set_int(&can_add_subject_, (caps.catalog || caps.create) ? 1 : 0);
    lv_subject_set_int(&has_server_subject_, caps.server ? 1 : 0);
    return source_;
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

void SpoolmanPanel::load_spools(bool quiet) {
    // A queued archive/delete/duplicate completion refetches the GLOBAL panel
    // and calls this; when that drain lands after fixture teardown ran
    // StaticPanelRegistry::destroy_all(), the getter has lazily resurrected a
    // shell whose init_subjects() never ran. Writing panel_state_subject_ on
    // that shell walks whatever recycled bytes the heap returned — in the
    // #1402 crashes they passed the INT type check and lv_subject_notify
    // segfaulted on an ASCII "pointer". Same guard shape as #1393: no-op
    // until the panel is live. Production never tears panels down mid-process,
    // so the shell only exists in tests.
    if (!are_subjects_initialized()) {
        return;
    }

    const std::shared_ptr<helix::ISpoolSource> source = select_source();
    const auto tok = lifetime_.token();
    // The source tells the panel when the spools changed elsewhere; the list is rebuilt
    // where it stands.
    source->set_on_change([this, tok]() {
        tok.defer("SpoolmanPanel::source_changed", [this]() {
            preserve_scroll_ = true;
            load_spools(/*quiet=*/true);
        });
    });

    if (!quiet) {
        set_state(SpoolmanPanelState::LOADING);
    }

    const std::string name = get_name();

    source->currency([this, tok](const std::string& currency) {
        tok.defer([this, currency]() { currency_ = currency; });
    });

    source->list(
        [this, tok, name](helix::SpoolListing listing) {
            spdlog::debug("[{}] Received {} spools", name, listing.spools.size());
            tok.defer([this, listing = std::move(listing)]() {
                cached_spools_ = listing.spools;
                sort_spools_by_recency(cached_spools_);
                active_spool_id_ = listing.active_id;
                populate_spool_list();
            });
        },
        [this, name, tok](const std::string& message) {
            spdlog::error("[{}] Failed to fetch spools: {}", name, message);
            tok.defer([this]() {
                cached_spools_.clear();
                update_search_hint(0);
                lv_subject_set_int(&location_filter_shown_subject_, 0);
                set_state(SpoolmanPanelState::FAILED);
            });
        });
}

// UI State Management

void SpoolmanPanel::set_state(SpoolmanPanelState state) {
    lv_subject_set_int(&panel_state_subject_, static_cast<int32_t>(state));
}

void SpoolmanPanel::update_search_hint(size_t spool_count) {
    if (!search_box_) {
        return;
    }
    char buf[64];
    if (spool_count == 0) {
        snprintf(buf, sizeof(buf), "%s", lv_tr("Search spools..."));
    } else {
        snprintf(buf, sizeof(buf),
                 helix::ui::tr_plural("Search %zu spool...", "Search %zu spools...", spool_count),
                 spool_count);
    }
    lv_textarea_set_placeholder_text(search_box_, buf);
}

std::unordered_map<int, std::string> SpoolmanPanel::loaded_places() const {
    std::unordered_map<int, std::string> places;
    helix::AmsState& ams = helix::AmsState::instance();
    const std::optional<helix::SlotInfo> external = ams.get_external_spool_info();
    std::optional<helix::AmsSystemInfo> lanes;
    if (const helix::AmsBackend* backend = ams.get_backend()) {
        lanes = backend->get_system_info();
    }
    for (const SpoolInfo& spool : cached_spools_) {
        const helix::LinkedSpool link = spool.link();
        if (!link.any()) {
            continue;
        }
        for (int i = 0; lanes && i < lanes->total_slots; ++i) {
            const helix::SlotInfo* lane = lanes->get_slot_global(i);
            if (lane && helix::spool_link_of(*lane) == link) {
                places.emplace(spool.id, helix::ui::active_place_label(i));
                break;
            }
        }
        if (external && helix::spool_link_of(*external) == link) {
            places.emplace(spool.id, helix::ui::active_place_label(helix::ui::kExternalSpoolSlot));
        }
    }
    return places;
}

// Cache Lookup

const SpoolInfo* SpoolmanPanel::find_cached_spool(int spool_id) const {
    auto it = std::find_if(cached_spools_.begin(), cached_spools_.end(),
                           [spool_id](const SpoolInfo& s) { return s.id == spool_id; });
    return it != cached_spools_.end() ? &(*it) : nullptr;
}

// Spool List Population

void SpoolmanPanel::populate_spool_list() {
    // An archive or delete answering after close refetches with no tree to fill.
    if (!spool_list_) {
        return;
    }

    if (cached_spools_.empty()) {
        update_search_hint(0);
        lv_subject_set_int(&location_filter_shown_subject_, 0);
        set_state(SpoolmanPanelState::EMPTY);
        return;
    }

    // Sync search_query_ from the actual search box text so the filter always
    // matches what the user sees (handles refresh after wizard completion, etc.)
    if (search_box_) {
        const char* text = lv_textarea_get_text(search_box_);
        search_query_ = text ? text : "";
    }

    update_location_filter_dropdown();
    apply_filter();

    if (filtered_spools_.empty()) {
        set_state(SpoolmanPanelState::EMPTY);
        return;
    }

    // Show the list before populating it: a hidden list is left out of the flex layout and
    // measures its full content height, which makes every row look visible.
    set_state(SpoolmanPanelState::SPOOLS);
    list_view_.set_places(loaded_places());
    list_view_.populate(filtered_spools_, active_spool_id_, preserve_scroll_);
    preserve_scroll_ = false; // Reset after use

    spdlog::debug("[{}] Populated {} spool rows (filtered from {})", get_name(),
                  filtered_spools_.size(), cached_spools_.size());
}

void SpoolmanPanel::apply_filter() {
    auto location_filtered = filter_by_location(cached_spools_);
    filtered_spools_ = filter_spools(location_filtered, search_query_);
    update_search_hint(location_filtered.size());
}

void SpoolmanPanel::update_location_filter_dropdown() {
    lv_obj_t* dropdown = helix::ui::find_required(overlay_root_, "location_filter", get_name());
    if (!dropdown) {
        return;
    }

    // Defensive guard against potential re-entry. LVGL 9.5 does not fire
    // value_changed from lv_dropdown_set_options(), but we guard anyway
    // in case future versions change that behavior.
    if (updating_location_dropdown_) {
        return;
    }
    updating_location_dropdown_ = true;

    // Collect unique non-empty locations
    std::vector<std::string> locations;
    for (const auto& spool : cached_spools_) {
        if (!spool.location.empty()) {
            if (std::find(locations.begin(), locations.end(), spool.location) == locations.end()) {
                locations.push_back(spool.location);
            }
        }
    }

    // No location to filter by, no filter.
    lv_subject_set_int(&location_filter_shown_subject_, locations.empty() ? 0 : 1);
    if (locations.empty()) {
        selected_location_.clear();
        updating_location_dropdown_ = false;
        return;
    }

    // Sort alphabetically
    std::sort(locations.begin(), locations.end());

    // Build options string: "All\nLocation1\nLocation2\n..."
    std::string options = lv_tr("All");
    for (const auto& loc : locations) {
        options += "\n" + loc;
    }
    lv_dropdown_set_options(dropdown, options.c_str());

    // Restore or reset selection
    if (!selected_location_.empty()) {
        auto it = std::find(locations.begin(), locations.end(), selected_location_);
        if (it != locations.end()) {
            uint32_t idx = static_cast<uint32_t>(std::distance(locations.begin(), it)) + 1;
            lv_dropdown_set_selected(dropdown, idx);
        } else {
            // Previously selected location no longer exists
            selected_location_.clear();
            lv_dropdown_set_selected(dropdown, 0);
        }
    } else {
        // Ensure "All" is selected (lv_dropdown_set_options resets internally,
        // but be explicit for clarity)
        lv_dropdown_set_selected(dropdown, 0);
    }

    updating_location_dropdown_ = false;
}

std::vector<SpoolInfo>
SpoolmanPanel::filter_by_location(const std::vector<SpoolInfo>& spools) const {
    if (selected_location_.empty()) {
        return spools;
    }
    std::vector<SpoolInfo> result;
    for (const auto& spool : spools) {
        if (spool.location == selected_location_) {
            result.push_back(spool);
        }
    }
    return result;
}

// Spool Selection

void SpoolmanPanel::handle_spool_clicked(lv_obj_t* row) {
    if (!row)
        return;

    void* user_data = lv_obj_get_user_data(row);
    int spool_id = static_cast<int>(reinterpret_cast<intptr_t>(user_data));

    spdlog::info("[{}] Spool {} clicked", get_name(), spool_id);

    const SpoolInfo* spool = find_cached_spool(spool_id);
    if (!spool) {
        spdlog::warn("[{}] Spool {} not found in cache", get_name(), spool_id);
        return;
    }

    open_spool_menu(*spool, row);
}

void SpoolmanPanel::open_spool_menu(const SpoolInfo& spool, lv_obj_t* anchor) {
    context_menu_.set_action_callback([this](helix::ui::SpoolmanContextMenu::MenuAction action,
                                             int id) { handle_context_action(action, id); });

    // Show the context menu around the row. Archive is withheld for the
    // active spool — it is feeding the printer.
    context_menu_.show_for_spool(lv_screen_active(), spool, anchor, spool.id != active_spool_id_,
                                 currency_, shown_source()->caps());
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
    lv_obj_t* anchor = spool_list_;
    for (uint32_t i = 0; i < lv_obj_get_child_count(spool_list_.get()); ++i) {
        lv_obj_t* row = lv_obj_get_child(spool_list_, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(row) &&
            static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(row))) == spool.id) {
            anchor = row;
        }
    }
    open_spool_menu(*find_cached_spool(spool.id), anchor);
}

void SpoolmanPanel::handle_context_action(helix::ui::SpoolmanContextMenu::MenuAction action,
                                          int spool_id) {
    using MenuAction = helix::ui::SpoolmanContextMenu::MenuAction;

    switch (action) {
    case MenuAction::SET_ACTIVE:
        set_active_spool(spool_id);
        break;

    case MenuAction::EDIT:
        show_edit_modal(spool_id);
        break;

    case MenuAction::NEXT_LOAD:
        // The record in hand names the spool in the next-load line.
        if (const SpoolInfo* spool = find_cached_spool(spool_id)) {
            SpoolmanManager::cache_identity(*spool);
        }
        helix::ui::assign_next_load(spool_id);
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

// Scroll Handler

void SpoolmanPanel::on_scroll(lv_event_t* e) {
    auto* self = static_cast<SpoolmanPanel*>(lv_event_get_user_data(e));
    if (self) {
        self->list_view_.update_visible(self->filtered_spools_, self->active_spool_id_);
    }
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

SpoolmanPanel& get_global_spoolman_panel() {
    return helix::lazy_global<SpoolmanPanel>("SpoolmanPanel");
}
