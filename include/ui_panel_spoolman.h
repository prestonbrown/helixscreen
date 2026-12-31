// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_search_debounce.h"
#include "ui_spoolman_list_view.h"
#include "ui_widget_ref.h"

#include "core/observer_guard.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "overlay_base.h"
#include "spool_place.h"
#include "spool_source.h"
#include "spool_source_history.h"
#include "spoolman_types.h" // For SpoolInfo
#include "subject_managed_panel.h"
#if !defined(HELIX_PLATFORM_ESP32) // the K-Touch image has no row menu or spool editor
#include "ui_filament_slot_picker.h"
#include "ui_spool_wizard.h"
#include "ui_spoolman_context_menu.h"
#include "ui_spoolman_edit_overlay.h"
#endif

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

/**
 * @brief Panel display state for reactive visibility binding
 */
enum class SpoolmanPanelState : int32_t {
    LOADING = 0, ///< Showing loading spinner
    EMPTY = 1,   ///< Showing empty state (no spools)
    SPOOLS = 2,  ///< Showing spool list
    FAILED = 3   ///< The read failed; a tap reads again
};

/**
 * @brief My Spools: the printer's spools, from Spoolman or the local registry
 *
 * Lists all spools of the printer's spool source (helix::ISpoolSource), most recently used
 * first, with search and a location filter. A tap on a spool opens its menu.
 *
 * Opened for a place (show_for_place()), it fills it: each row has Use, the place's own spool
 * comes first, and a printer with no spool source lists what its lanes have held. Browsing is
 * only accessible while spool_source_available=1.
 *
 * The row menu, scanning and editing are in ui_panel_spoolman_actions.cpp, which the K-Touch
 * image leaves out: there a tap on a row does what Use does.
 */
class SpoolmanPanel : public OverlayBase {
  public:
    SpoolmanPanel();
    ~SpoolmanPanel() override;

    // OverlayBase interface
    void init_subjects() override;
    void deinit_subjects();
    void register_callbacks() override;
    lv_obj_t* create(lv_obj_t* parent) override;
    const char* get_name() const override {
        return "Spoolman";
    }
    const char* xml_component() const override {
        return "spoolman_panel";
    }
    bool destroy_on_close() const override {
        return true;
    }

    // Lifecycle hooks
    void before_show() override;
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;

    // Public API
    lv_obj_t* get_panel() const {
        return overlay_root_;
    }

    /// Open the list to fill @p place. @p used runs after a spool was put there, once the list
    /// is closing. @p new_spool is what New Spool does; unset, the lane editor's new-spool form
    /// opens on the place. False, saying why, when the place cannot be filled now.
    bool show_for_place(lv_obj_t* parent, helix::ui::SpoolPlace place,
                        std::function<void()> used = {}, std::function<void()> new_spool = {});

    /// The slot the list is open to fill, also while another view covers it.
    [[nodiscard]] std::optional<int> choosing_for() const;

    /**
     * @brief Refresh spool list from Spoolman server
     *
     * Fetches all spools via IMoonrakerAPI and updates the UI.
     * Shows loading state during fetch, empty state if no spools.
     */
    void refresh_spools();

    /// Open the lane editor's add form for a spool no lane holds, when the source adds
    /// spools by hand and has no catalog wizard. False when the wizard is the way to add.
    bool add_spool_by_hand();

  private:
    // UI Widget Pointers
    helix::ui::WidgetRef spool_list_;
    helix::ui::WidgetRef search_box_;

    void on_ui_destroyed() override;

    /// What the list was opened to fill.
    struct Choosing {
        helix::ui::SpoolPlace place;
        std::function<void()> used;
        std::function<void()> new_spool;
        /// The filament backend the place belongs to.
        uint64_t generation = 0;
    };
    std::optional<Choosing> choosing_; ///< unset: browsing
    std::optional<Choosing> pending_;  ///< what the open under way is for

    // State
    std::shared_ptr<helix::ISpoolSource> source_;
    /// source_ when it is the lane history, else null.
    std::shared_ptr<helix::LaneHistorySpoolSource> history_;
    std::vector<SpoolInfo> cached_spools_;
    std::vector<std::string>
        catalog_ids_; ///< the lane history's products, as SpoolListing has them
    std::vector<SpoolInfo> filtered_spools_; ///< Filtered view of cached_spools_
    int active_spool_id_ = -1;
    std::string currency_; ///< Spoolman's currency code, for the spool menu's price line

    std::string search_query_;
    std::string selected_location_;           ///< Currently selected location filter ("" = All)
    bool updating_location_dropdown_ = false; ///< Guard against dropdown event feedback loop
    helix::ui::SearchDebounce search_debounce_;

    // Virtualized List View
    helix::ui::SpoolmanListView list_view_;
    /// While browsing, the rows follow what the lanes and the external spool hold.
    ObserverGuard lanes_observer_;
    ObserverGuard external_observer_;
    helix::LinkedSpool external_link_; ///< the external spool the list was last read for
    void watch_places();
    /// Set by before_show(): the next activation is a fresh open, not an uncover.
    bool show_top_ = false; ///< the next reload starts at the top of the list
    bool fresh_open_ = false;
    /// The spool editor or the scanner is over the list: the list, source and filters stay
    /// as they are.
    bool covered_by_edit_ = false;
    bool preserve_scroll_ = false; ///< Preserve scroll position on next populate

    SubjectManager subjects_;              ///< RAII subject manager
    helix::Subject panel_state_subject_{}; ///< Panel display state (loading/empty/spools)
    /// 1 = the source can create spools (the add wizard), else the Add action is hidden.
    helix::Subject can_add_subject_{};
    /// 1 = the source has a server whose settings the header's cog opens.
    helix::Subject has_server_subject_{};
    /// 1 = the location filter is offered: at least one spool names a location.
    helix::Subject location_filter_shown_subject_{};
    helix::Subject for_place_subject_{};    ///< 1 = the list fills a place
    helix::Subject place_text_subject_{};   ///< "For Lane 3"
    helix::Subject search_shown_subject_{}; ///< 0 = the source has nothing to search
    char place_text_buf_[64] = {};
    // Private Methods
    friend class SpoolmanPanelTestAccess;

    [[nodiscard]] const SpoolInfo* find_cached_spool(int spool_id) const;

    /// The source the printer's spools come from now; remembered for the actions that follow.
    std::shared_ptr<helix::ISpoolSource> select_source();
    /// The source of the rows on screen, whose ids a row's action acts on.
    std::shared_ptr<helix::ISpoolSource> shown_source();
    /// Read the spools. @p quiet keeps the list on screen while it reads, for a change the
    /// source reports.
    void load_spools(bool quiet);

    void populate_spool_list();
    void apply_filter();
    void update_location_filter_dropdown();
    std::vector<SpoolInfo> filter_by_location(const std::vector<SpoolInfo>& spools) const;
    void set_state(SpoolmanPanelState state);
    /// The search field's hint counts the spools there are to search.
    void update_search_hint(size_t spool_count);
    /// Which lane or external spool holds each cached spool.
    std::unordered_map<int, std::string> loaded_places() const;
    /// The spool the place to fill holds.
    [[nodiscard]] helix::LinkedSpool held_spool() const;
    /// What a row says about @p spool while the list fills a place.
    [[nodiscard]] helix::ui::SpoolRowChoice row_choice(const SpoolInfo& spool) const;
    /// Whether rows open a menu; without one a tap does what Use does.
    [[nodiscard]] bool has_row_menu() const;
    /// Put the listed spool @p row_id in the place and close the list.
    void use_spool(int row_id);
    /// New Spool while filling a place.
    void new_spool_for_place();

    void handle_spool_clicked(lv_obj_t* row);
#if !defined(HELIX_PLATFORM_ESP32)
    void open_spool_menu(const SpoolInfo& spool, lv_obj_t* anchor);
    void handle_scan();
    void handle_scanned(const SpoolInfo& spool);
    void handle_context_action(helix::ui::SpoolmanContextMenu::MenuAction action, int spool_id);
    void duplicate_spool(int spool_id);
    void archive_spool(int spool_id);
    void delete_spool(int spool_id);

    /// "Display Name (#id)" for a confirm dialog, falling back to "Spool #id"
    /// when the spool is no longer in the cache.
    [[nodiscard]] std::string confirmation_spool_desc(int spool_id) const;

    void show_edit_modal(int spool_id);
#if HELIX_HAS_LABEL_PRINTER
    void print_label_for_spool(int spool_id);
#endif
    /// "Use..." while browsing: asks which place the spool goes to, or takes the only one.
    void ask_where(int spool_id);
    /// @p place unset: the next lane loaded. @p generation is the filament backend asked about.
    void use_in(const SpoolInfo& spool, const std::optional<helix::ui::SpoolPlace>& place,
                uint64_t generation);
    /// The row showing @p spool_id, else the list itself.
    [[nodiscard]] lv_obj_t* row_for(int spool_id) const;

    /// Opens the add wizard, or the add form where the source has no catalog.
    void add_spool();

    helix::ui::SpoolmanContextMenu context_menu_;
    helix::ui::FilamentSlotPicker use_picker_;
    helix::ui::SpoolEditOverlay edit_panel_;
#endif

    // Virtualized list scroll handler
    static void on_scroll(lv_event_t* e);
};

// Global Instance Accessors

/**
 * @brief Get global SpoolmanPanel instance
 * @return Reference to the singleton panel
 *
 * Creates the instance on first call. Used by static callbacks.
 */
// Defined out of line: the ESP32 build, which excludes this panel, supplies its own.
SpoolmanPanel& get_global_spoolman_panel();
