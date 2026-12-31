// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_spoolman.h"

#include "ui_ams_edit_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_nav.h"
#include "ui_panel_common.h"
#include "ui_spool_canvas.h"
#include "ui_toast_manager.h"

#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_catalog.h"
#include "i18n_plural.h"
#include "lvgl.h"
#include "spool_change.h"
#include "spool_save_queue.h"
#include "spoolman_types.h"
#include "system/subject_registry.h"
#include "ui/ui_widget_helpers.h"
#if !defined(HELIX_PLATFORM_ESP32) // no Spoolman, registry or scanner in the K-Touch image
#include "ui_spoolman_overlay.h"

#include "spool_source_registry.h"
#include "spool_source_spoolman.h"
#include "spoolman_manager.h"
#endif

#include <spdlog/fmt/fmt.h>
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
        UI_MANAGED_SUBJECT_INT(for_place_subject_, 0, "spoolman_panel_for_place", subjects_);
        UI_MANAGED_SUBJECT_STRING(place_text_subject_, place_text_buf_, "", "spoolman_panel_place",
                                  subjects_);
        UI_MANAGED_SUBJECT_INT(search_shown_subject_, 1, "spoolman_panel_search_shown", subjects_);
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
        {"on_spoolman_use_clicked",
         [](lv_event_t* e) {
             lv_obj_t* row = lv_obj_get_parent(lv_event_get_current_target_obj(e));
             get_global_spoolman_panel().use_spool(
                 static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(row))));
         }},
        {"on_spoolman_settings_header_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             helix::ui::open_spoolman_settings(lv_screen_active());
#endif
         }},
        {"on_spoolman_refresh_clicked",
         [](lv_event_t*) {
             spdlog::debug("[Spoolman] Refresh clicked");
             get_global_spoolman_panel().refresh_spools();
         }},
        {"on_spoolman_scan_clicked",
         [](lv_event_t*) {
#if !defined(HELIX_PLATFORM_ESP32)
             get_global_spoolman_panel().handle_scan();
#endif
         }},
        {"on_spoolman_retry_clicked",
         [](lv_event_t*) { get_global_spoolman_panel().refresh_spools(); }},
        {"on_spoolman_add_spool_clicked",
         [](lv_event_t*) {
             auto& panel = get_global_spoolman_panel();
             if (panel.choosing_) {
                 panel.new_spool_for_place();
                 return;
             }
#if !defined(HELIX_PLATFORM_ESP32)
             panel.add_spool_by_hand();
#endif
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

    choosing_ = std::exchange(pending_, std::nullopt);
    lv_subject_set_int(&for_place_subject_, choosing_ ? 1 : 0);
    const std::string chip =
        choosing_ ? fmt::format(fmt::runtime(lv_tr("For {}")), choosing_->place.label)
                  : std::string();
    lv_subject_set_string(&place_text_subject_, chip.c_str());
    if (choosing_) {
        list_view_.set_choosing([this](const SpoolInfo& spool) { return row_choice(spool); });
    } else {
        list_view_.set_choosing({});
    }
}

bool SpoolmanPanel::show_for_place(lv_obj_t* parent, helix::ui::SpoolPlace place,
                                   std::function<void()> used, std::function<void()> new_spool) {
    const bool open = overlay_root_ && helix::nav::is_in_stack(overlay_root_);
    if (open && (choosing_ || !used)) {
        return false;
    }
    // A save for the place that has not landed would list it as it was.
    if (helix::ui::SpoolSaveQueue::instance().busy(place.slot_index)) {
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Still saving this spool…"), 2500);
        return false;
    }
    pending_ = Choosing{std::move(place), std::move(used), std::move(new_spool),
                        helix::AmsState::instance().backend_generation()};
    if (open) {
        // The caller covers the list the user was browsing: it closes, and the list below
        // is the one to choose from. Its New Spool opens a form of its own.
        const std::function<void()> uncover = std::exchange(pending_->used, {});
        pending_->new_spool = {};
        before_show();
        uncover();
        return true;
    }
    const bool shown = show(parent);
    if (!shown) {
        pending_.reset();
    }
    return shown;
}

void SpoolmanPanel::on_activate() {
    // Call base class first
    OverlayBase::on_activate();
    watch_places();

    spdlog::debug("[{}] on_activate()", get_name());
    covered_by_edit_ = false;

    if (std::exchange(fresh_open_, false)) {
        refresh_spools();
    } else {
        // Uncovered (an edit saved, a print ended): the same list again, reloaded where it
        // stands, under the same filters.
        preserve_scroll_ = !std::exchange(show_top_, false);
        load_spools(/*quiet=*/true);
    }

#if !defined(HELIX_PLATFORM_ESP32)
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
#endif
}

static helix::LinkedSpool external_spool_link() {
    return helix::spool_link_of(
        helix::AmsState::instance().get_external_spool_info().value_or(helix::SlotInfo{}));
}

void SpoolmanPanel::watch_places() {
    if (choosing_) {
        return;
    }
    helix::AmsState& ams = helix::AmsState::instance();
    using helix::ui::observe;
    // The first notification arrives before anything is listed and does nothing.
    lanes_observer_ = observe<int>(
        ams.get_slots_version_subject(), this,
        [](SpoolmanPanel* self, int) {
            if (!self->cached_spools_.empty()) {
                self->preserve_scroll_ = true;
                self->populate_spool_list();
            }
        },
        ams.get_subjects_lifetime());
    // The external spool is the active one where it feeds, so the list is read again when
    // another spool is there. Its subject also reports weights and unchanged re-reads.
    external_link_ = external_spool_link();
    external_observer_ = observe<int>(
        ams.get_external_spool_color_subject(), this,
        [](SpoolmanPanel* self, int) {
            const helix::LinkedSpool now = external_spool_link();
            if (now == std::exchange(self->external_link_, now) || self->cached_spools_.empty()) {
                return;
            }
            self->preserve_scroll_ = true;
            self->load_spools(/*quiet=*/true);
        },
        ams.get_subjects_lifetime());
}

std::optional<int> SpoolmanPanel::choosing_for() const {
    if (!choosing_ || !overlay_root_ || !helix::nav::is_in_stack(overlay_root_)) {
        return std::nullopt;
    }
    return choosing_->place.slot_index;
}

void SpoolmanPanel::on_ui_destroyed() {
#if !defined(HELIX_PLATFORM_ESP32)
    helix::set_registry_session_listener({});
#endif
    spool_list_ = nullptr;
    search_box_ = nullptr;
    list_view_.cleanup();
}

void SpoolmanPanel::on_deactivating(DeactivateReason reason) {
#if !defined(HELIX_PLATFORM_ESP32)
    SpoolmanManager::instance().stop_spoolman_polling();
    helix::set_registry_session_listener({});
    use_picker_.hide();
#endif
    lanes_observer_.reset();
    external_observer_.reset();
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
        history_.reset();
    }
    // choosing_ stays: a view that covers the list hands it back with its chip and Use buttons.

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
    std::shared_ptr<helix::ISpoolSource> selected;
#if !defined(HELIX_PLATFORM_ESP32)
    selected = helix::current_spool_source();
#endif
    std::shared_ptr<helix::LaneHistorySpoolSource> history;
    if (!selected) {
#if !defined(HELIX_PLATFORM_ESP32)
        // Browsing opens only while a source is selected; one that went away mid-session
        // answers from Spoolman.
        if (!choosing_) {
            selected = std::make_shared<helix::SpoolmanSpoolSource>();
        }
#endif
        if (!selected) {
            history = history_
                          ? history_
                          : std::make_shared<helix::LaneHistorySpoolSource>(get_moonraker_api());
            selected = history;
        }
    }
    // Selecting the same source again leaves the panel listening to it.
    if (source_ && source_ != selected) {
        source_->set_on_change({});
    }
    source_ = std::move(selected);
    history_ = std::move(history);
    const helix::SpoolSourceCaps& caps = source_->caps();
    // A place can always be given a new spool, in the lane editor's form.
    lv_subject_set_int(&can_add_subject_, (choosing_ || caps.catalog || caps.create) ? 1 : 0);
    lv_subject_set_int(&has_server_subject_, caps.server ? 1 : 0);
    lv_subject_set_int(&search_shown_subject_, history_ ? 0 : 1);
    return source_;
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
                catalog_ids_ = listing.catalog_ids;
#if !defined(HELIX_PLATFORM_ESP32)
                // The lane history comes newest first and states no times to sort by.
                if (!history_) {
                    sort_spools_by_recency(cached_spools_);
                }
#endif
                active_spool_id_ = listing.active_id;
                populate_spool_list();
            });
        },
        [this, name, tok, quiet](const std::string& message) {
            spdlog::error("[{}] Failed to fetch spools: {}", name, message);
            tok.defer([this, quiet]() {
                if (quiet && !cached_spools_.empty()) {
                    populate_spool_list(); // nobody asked for this read: the rows it had
                    return;
                }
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
    filtered_spools_ =
        search_query_.empty() ? location_filtered : filter_spools(location_filtered, search_query_);
    update_search_hint(location_filtered.size());

    // The spool the place holds leads, so it is in sight whatever its age.
    const helix::LinkedSpool held = held_spool();
    const auto current = std::find_if(
        filtered_spools_.begin(), filtered_spools_.end(),
        [&held](const SpoolInfo& spool) { return held.any() && spool.link() == held; });
    if (current != filtered_spools_.end()) {
        std::rotate(filtered_spools_.begin(), current, current + 1);
    }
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

// Filling a place

helix::LinkedSpool SpoolmanPanel::held_spool() const {
    return choosing_ ? helix::spool_link_of(helix::ui::read_spool_place(choosing_->place))
                     : helix::LinkedSpool{};
}

helix::ui::SpoolRowChoice SpoolmanPanel::row_choice(const SpoolInfo& spool) const {
    helix::ui::SpoolRowChoice choice;
    if (!choosing_) {
        return choice;
    }
    const helix::ui::SpoolPlace& place = choosing_->place;
    const helix::LinkedSpool held = held_spool();
    choice.current = held.any() && spool.link() == held;
    if (choice.current) {
        return choice;
    }
    choice.refused = !helix::ui::spool_place_refusal(place, spool).empty();
    if (spool.id <= 0) {
        return choice;
    }
    const int holder = helix::ui::spool_holder(spool.link(), place.slot_index);
    if (holder != -1) {
        const bool pinned = place.slot_index != helix::ui::kSpoolTargetSlot &&
                            helix::ui::holder_feeds_print(holder);
        choice.held_in =
            fmt::format(fmt::runtime(pinned ? lv_tr("in {}, feeding the print") : lv_tr("in {}")),
                        helix::ui::active_place_label(holder));
    }
    return choice;
}

bool SpoolmanPanel::has_row_menu() const {
#if defined(HELIX_PLATFORM_ESP32)
    return false;
#else
    return !history_;
#endif
}

void SpoolmanPanel::use_spool(int row_id) {
    const SpoolInfo* found = find_cached_spool(row_id);
    if (!choosing_ || !found) {
        return;
    }
    if (choosing_->generation != helix::AmsState::instance().backend_generation()) {
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("Not saved: the printer changed."), 3000);
        helix::nav::go_back();
        return;
    }
    helix::ui::SpoolPick pick{*found, {}};
    std::optional<helix::printer::FilamentCatalog> catalog;
    if (history_) {
        const auto listed = static_cast<size_t>(-found->id - 1);
        if (found->id < 0 && listed < catalog_ids_.size()) {
            pick.catalog_id = catalog_ids_[listed];
        }
        pick.spool.id = 0;
        if (!pick.catalog_id.empty()) {
            catalog = helix::printer::FilamentCatalog::load_full();
        }
    }
    if (!helix::ui::assign_spool(choosing_->place, pick, get_moonraker_api(),
                                 catalog ? &*catalog : nullptr)) {
        // Refused, and said why: the rows follow what refused it.
        preserve_scroll_ = true;
        populate_spool_list();
        return;
    }
    const std::function<void()> used = choosing_->used;
    helix::nav::go_back();
    if (used) {
        used();
    }
}

void SpoolmanPanel::new_spool_for_place() {
    const Choosing choosing = *choosing_;
    helix::nav::go_back();
    if (choosing.new_spool) {
        choosing.new_spool();
        return;
    }
    helix::ui::get_ams_edit_overlay().show_for_place(lv_screen_active(), choosing.place,
                                                     get_moonraker_api(),
                                                     helix::ui::EditorEvent::Entry::New);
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

#if !defined(HELIX_PLATFORM_ESP32)
    if (has_row_menu()) {
        open_spool_menu(*spool, row);
        return;
    }
#endif
    use_spool(spool_id);
}

// Scroll Handler

void SpoolmanPanel::on_scroll(lv_event_t* e) {
    auto* self = static_cast<SpoolmanPanel*>(lv_event_get_user_data(e));
    if (self) {
        self->list_view_.update_visible(self->filtered_spools_, self->active_spool_id_);
    }
}

SpoolmanPanel& get_global_spoolman_panel() {
    return helix::lazy_global<SpoolmanPanel>("SpoolmanPanel");
}
