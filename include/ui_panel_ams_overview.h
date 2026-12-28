// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_edit_overlay.h"
#include "ui_ams_sidebar.h"
#include "ui_bypass_spool_widget.h"
#include "ui_panel_base.h"
#include "ui_widget_ref.h"

#include "ams_state.h"
#include "ams_types.h"
#include "ams_unit_pages.h"
#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "display_numbering.h"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace helix::ui {

/// Width for every card of an overview row that overflows, chosen so the next card stands
/// partly past the row's right edge and shows there is more to scroll to. 0 when the row
/// fits and flex shares it. @p min_widths has one entry per card.
int32_t overview_peek_card_width(int32_t row_width, int32_t gap,
                                 const std::vector<int32_t>& min_widths);

/// How a row of overview tiles is laid out: every tile one width, @p across of them whole in
/// the row at once (the rest reached by scrolling, a tile at a time).
struct OverviewTileFit {
    int across = 0;
    int32_t width = 0;
};

/// Fits @p count tiles to a row @p row_w wide with @p gap between them. Each takes an equal
/// share of the row, as wide as the height left for its art (@p art_room_h, the art standing
/// 3:4) allows, and never narrower than @p min_w nor than a little under half that largest
/// width. When the row cannot hold them all that wide, it shows as many whole tiles as fit,
/// sharing the row exactly, so none is cut off at its edge.
OverviewTileFit overview_tile_fit(int count, int32_t row_w, int32_t gap, int32_t art_room_h,
                                  int32_t min_w);

/// Whether an art tile @p tile_w wide keeps its environment readout, @p readout_w wide, over
/// its own art: the readout may cover the art's right side, never more than half the tile.
inline bool overview_tile_holds_readout(int32_t tile_w, int32_t readout_w) {
    return readout_w > 0 && readout_w * 2 <= tile_w;
}

/// The inputs a unit card's lane bars are built from.
struct LaneBarsGeometry {
    int first_slot = -1;
    int slot_count = 0;
    int32_t width = 0;
    /// One bit per lane, set when that lane's spool lives upstream of the
    /// unit (a fed head's chain ends at its routed bay): those lanes get no
    /// spool box here, the upstream lane already draws the box.
    uint32_t upstream_mask = 0;
    int32_t height = 0; ///< A tile's bars take the art area's height
};

/// Whether bars built for @p built must be rebuilt for @p now. Each bar binds
/// a global slot index, so a unit whose start shifts with an unchanged lane
/// count still needs new bars; color, fill and state repaint in place.
inline bool lane_bars_stale(const LaneBarsGeometry& built, const LaneBarsGeometry& now) {
    return built.first_slot != now.first_slot || built.slot_count != now.slot_count ||
           built.width != now.width || built.upstream_mask != now.upstream_mask ||
           built.height != now.height;
}

/// What a unit card does with its environment readout.
enum class CardEnvironment {
    None,    ///< The unit reports no temperature or humidity
    Line,    ///< One line under the bars, in place of the lane count
    Dropped, ///< Left to the unit's own page; the lane count keeps the line
};

/// How a unit card spends its content width.
struct UnitCardFit {
    int bars_shown = 0;
    CardEnvironment environment = CardEnvironment::None;
};

/// The bars come first: every lane gets a bar while they fit at @p bar_min_w
/// apart by @p bar_gap across @p content_w. The environment line only takes the
/// line under them when it fits the card width and the bars show every lane;
/// a unit with more lanes than fit keeps its lane count there instead.
/// @param env_line_w width of the one-line readout, 0 when the unit has none
inline UnitCardFit decide_unit_card_fit(int32_t content_w, int lanes, int32_t bar_min_w,
                                        int32_t bar_gap, int32_t env_line_w) {
    UnitCardFit fit;
    if (lanes > 0 && bar_min_w > 0 && content_w >= bar_min_w) {
        const int32_t fitting = (content_w + bar_gap) / (bar_min_w + bar_gap);
        fit.bars_shown = fitting < lanes ? static_cast<int>(fitting) : lanes;
    }
    if (env_line_w <= 0) {
        fit.environment = CardEnvironment::None;
    } else if (fit.bars_shown < lanes || env_line_w > content_w) {
        fit.environment = CardEnvironment::Dropped;
    } else {
        fit.environment = CardEnvironment::Line;
    }
    return fit;
}

} // namespace helix::ui

/**
 * @file ui_panel_ams_overview.h
 * @brief Multi-unit AMS system overview panel with a paging unit view
 *
 * Overview mode shows a zoomed-out view of all AMS units as compact cards above the system
 * path canvas. Each card displays slot color bars (reusing ams_mini_status visual pattern).
 *
 * Tapping a unit card zooms into the unit view: one unit per page, its spool box above the
 * filament path drawn the whole way from its lanes through the hub and buffer to the
 * toolhead. Paging (arrows, a horizontal swipe, page dots) swaps the unit and its lanes and
 * leaves everything downstream where it is. Units that feed the same hub are consecutive
 * pages, and the hub shows the ones on other pages as dashed stubs (see ams_unit_pages.h for
 * the grouping). Back returns to the overview; Back from the overview leaves the panel.
 *
 * Only shown for multi-unit setups (2+ units). Single-unit setups
 * skip this and go directly to the AMS detail panel.
 */
namespace helix {
class AmsPanelTestAccess;
}

class AmsOverviewPanel : public PanelBase {
    friend class helix::AmsPanelTestAccess;

  public:
    AmsOverviewPanel(helix::PrinterState& printer_state, helix::IMoonrakerAPI* api);
    ~AmsOverviewPanel() override;

    // PanelBase Interface
    void init_subjects() override;
    void setup(lv_obj_t* panel, lv_obj_t* parent_screen) override;
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    /// Hosted in a side band, deactivating only closes the slot menu, so it is
    /// safe while that is closed. Open as an overlay it holds the rebuild:
    /// rebuild() keeps a tree that is showing, and the held rebuild drops it
    /// once it closes.
    [[nodiscard]] bool rebuild_safe() const override;

    [[nodiscard]] const char* get_name() const override {
        return "AMS Overview";
    }

    /// The multi-unit overview canvas lays units out across the width.
    [[nodiscard]] bool uses_full_content_width() const override {
        return true;
    }

    /// Multi-unit filament overview — same reasoning as AmsPanel: a place
    /// users park, so full width, and its drill-downs inherit that. #1178
    [[nodiscard]] bool is_destination() const override {
        return true;
    }
    [[nodiscard]] const char* get_xml_component_name() const override {
        return "ams_overview_panel";
    }

    [[nodiscard]] lv_obj_t* get_panel() const {
        return panel_;
    }

    /**
     * @brief Refresh unit cards from backend state
     */
    void refresh_units();

    /**
     * @brief Clear panel reference before UI destruction
     */
    void clear_panel_reference();

    /// The overlay was closed. Stops the sidebar, returns to the overview and frees the unit
    /// view's path canvas buffer; the widget tree stays for the next open.
    void on_closed();

    /// The close callback every open registers: runs on_closed() on the instance.
    static void run_close();

    /// A hidden cached tree is dropped instead of rebuilt; a shown one is left.
    bool rebuild() override;

    /**
     * @brief Zoom from the overview into the unit view, open on the page of unit @p unit_index
     * @param unit_index position in AmsSystemInfo::units
     */
    void show_unit_view(int unit_index);

    /**
     * @brief Return from the unit view to the overview cards
     */
    void show_overview();

    /**
     * @brief Leave a unit view for the overview, at once; a no-op on the overview
     *
     * What closing the overlay does, and what the ultrawide side band does when
     * the Filament panel leaves the screen: the next visit starts at the overview.
     */
    void return_to_overview();

    /**
     * @brief Check if the unit view (rather than the overview) is on screen
     */
    [[nodiscard]] bool is_in_unit_view() const {
        return unit_view_active_;
    }

    // Paging (unit view)

    /// Step one page. False, and nothing changes, at the last (first) page.
    bool next_page();
    bool prev_page();
    /// A tap on an off-page chip beside the hub: side 0 pages back, 1 forward.
    static void on_offpage_chip(int side, void* user_data);
    /// A tap on the system path's "+N units" chip: scrolls the card row toward
    /// the units past that edge (side 0 left, 1 right).
    static void on_parked_chip(int side, void* user_data);

    /// The page on screen, or -1 with no pages.
    [[nodiscard]] int page() const {
        return page_;
    }
    [[nodiscard]] int page_count() const {
        return static_cast<int>(pages_.size());
    }

  private:
    // Unit Card Management
    struct UnitCard {
        lv_obj_t* card = nullptr;             // Card container (clickable)
        lv_obj_t* logo_image = nullptr;       // AMS type logo
        lv_obj_t* name_label = nullptr;       // Unit name
        lv_obj_t* bars_container = nullptr;   // Mini status bars
        lv_obj_t* slot_count_label = nullptr; // "4 slots"
        lv_obj_t* error_badge = nullptr;      // Error badge dot (top-right)
        lv_obj_t* art_stage = nullptr;        // Art tile: the box the art fills
        lv_obj_t* art = nullptr;              // Art tile: the unit_art widget
        lv_obj_t* readout_room = nullptr;     // Art tile: hidden when the readout does not fit
        bool tile = false;                    // A tile (art, or the lane bars) rather than a card
        bool has_art = false;                 // An art tile rather than a card
        lv_obj_t* env_line = nullptr;         // One-line environment readout
        int unit_index = -1;
        /// What the lane bars were built for; see lane_bars_stale().
        helix::ui::LaneBarsGeometry bars_built;
        /// Untruncated display name. name_label uses long_mode="dots", and LVGL
        /// rewrites that label's own buffer with the ellipsized text - so
        /// lv_label_get_text() cannot answer "how wide does this name want to
        /// be?", which is exactly what the compact rule has to measure.
        std::string display_name;
    };

    std::vector<UnitCard> unit_cards_;
    helix::ui::WidgetRef cards_row_;
    int32_t laid_out_row_width_ = 0; ///< The row width layout_unit_row() last sized the cards to
    helix::ui::WidgetRef system_path_;
    lv_obj_t* system_path_area_ = nullptr;

    // Shared bypass spool overlay (see include/ui_bypass_spool_widget.h). Lives
    // on top of system_path_ — the canvas only draws the connecting lines.
    helix::ui::BypassSpoolWidgets bypass_widgets_{};
    void update_bypass_widgets_position();

    // Unit view state
    static constexpr int kMaxDetailSlots = kAmsDetailMaxSlots;
    bool unit_view_active_ = false;         ///< The unit view is on screen, not the overview
    helix::ui::WidgetRef detail_container_; ///< Unit view root container (takes the swipe)
    lv_obj_t* path_container_ = nullptr;
    lv_obj_t* prev_button_ = nullptr;
    lv_obj_t* next_button_ = nullptr;
    helix::ui::WidgetRef page_dots_;
    AmsDetailWidgets detail_widgets_;         ///< Shared widget pointers for the spool box
    helix::ui::WidgetRef detail_path_canvas_; ///< Filament path visualization
    helix::ui::WidgetRef lane_row_; ///< The unit view's slot_container, its lanes' scroller
    helix::ui::WidgetRef detail_slot_widgets_[kMaxDetailSlots];
    int detail_slot_count_ = 0;
    static constexpr int kMaxRelayoutPasses = helix::ui::kAmsDetailMaxRelayoutPasses;
    /// How deep create_detail_slots() / resize_detail_slots() are in laying a unit out again.
    int relayout_passes_ = 0;
    int shown_unit_pos_ = -1; ///< Position in AmsSystemInfo::units of the unit on screen
    /// The picks that took effect (helix::ui::unit_art_effective_picks) when the unit view was
    /// laid out.
    std::map<std::string, std::string> laid_out_drawings_;
    /// helix::ui::lane_labels_layout_key() when the unit view was laid out.
    std::string laid_out_lane_labels_;

    // Pages
    std::vector<helix::ui::UnitPage> pages_;
    /// Per page, the unit's identity: how a page is recognised again after the system
    /// changes shape (a unit's position in the backend's list is not stable).
    std::vector<std::string> page_units_;
    int page_ = -1;
    std::string shown_unit_key_; ///< identity of the unit on screen
    int pages_refreshes_ = 0;    ///< sync_pages() runs, for tests

    // Observers
    ObserverGuard slots_version_observer_;
    ObserverGuard current_slot_observer_;    ///< Reactive highlight update when active slot changes
    ObserverGuard external_spool_observer_;  ///< Reactive updates when external spool color changes
    ObserverGuard bypass_active_observer_;   ///< Active ring follows bypass engage/disengage
    ObserverGuard filament_loaded_observer_; ///< Bypass path follows the toolhead sensor
    ObserverGuard always_show_bypass_observer_; ///< Node follows the always-show setting
    ObserverGuard dryer_version_observer_; ///< The stubs' drying glyph follows other units' dryers
    ObserverGuard page_count_observer_;    ///< The dots refit when pages come or go
    ObserverGuard lane_motion_observer_;   ///< The unit view's path streams a lane the unit moves
    ObserverGuard bowden_progress_observer_; ///< The unit view's tip follows a bowden move
    bool units_rebuild_pending_ = false; ///< Coalesces rapid slots_version observer notifications
    bool pages_sync_pending_ = false;    ///< One deferred sync_pages for every subject that fired
    bool open_ = false;       ///< Pushed and not yet closed; a closed panel's card observers wait
    int units_refreshes_ = 0; ///< refresh_units() runs, for tests

    // Setup Helpers
    /// Each card counts its unit's positions in @p backend's word for them
    /// (helix::lane_noun_for() its first lane), so a card reads "4 lanes" on AFC and
    /// "4 gates" on Happy Hare rather than always "4 slots".
    void create_unit_cards(const helix::AmsSystemInfo& info, const helix::AmsBackend& backend);
    // The mini bars take no current_slot: the active-lane outline comes from the
    // per-slot active-loaded subject, not from comparing against current_slot.
    /// Whether a unit is drawn as an art tile.
    static bool unit_has_art(const helix::AmsSystemInfo& info, int unit_index);
    void apply_card_art(UnitCard& card, const helix::AmsUnit& unit,
                        const helix::AmsSystemInfo& info);
    /// Size the cards to the row (see overview_peek_card_width), or the tiles (layout_tiles).
    void layout_unit_row();
    /// Every tile one width from overview_tile_fit(), its stage as tall as its art.
    void layout_tiles(int32_t row_width, int32_t gap);
    /// The height a tile's art may take: what the path does not need.
    [[nodiscard]] int32_t tile_art_room() const;
    /// Gives the path the height its tubes need to lean (overview_lean_shortfall)
    /// by shortening the tiles, never below their finger-sized minimum width, and
    /// takes it back when they no longer need it. True when the tiles changed.
    bool fit_path_room();
    /// Height taken from the tiles' art for the path, in pixels.
    int32_t path_extra_ = 0;
    /// The lean shortfall fit_path_room() last settled on, so a refresh that finds
    /// the same one does not lay the tiles out again.
    int32_t settled_need_ = INT32_MIN;
    /// Back to full-height tiles and no settled shortfall: the state of a row not yet fitted.
    void forget_path_room() {
        path_extra_ = 0;
        settled_need_ = INT32_MIN;
    }
    /// The share of the overview's column, in percent, the path below the tiles keeps.
    static constexpr int32_t kOverviewPathSharePct = 45;
    static void on_cards_row_resized(lv_event_t* e);
    void update_unit_card(UnitCard& card, const helix::AmsUnit& unit,
                          const helix::AmsBackend& backend);
    void create_mini_bars(UnitCard& card, const helix::AmsUnit& unit);
    void refresh_system_path(const helix::AmsSystemInfo& info, int current_slot);
    /// Re-sample every unit card's centre and push it to the path canvas. Must run
    /// on every card-row scroll, not just on refresh - see on_cards_row_scrolled().
    /// @param relayout flush pending layout first; false on the scroll path, where
    ///                 coordinates are already current and a relayout would re-enter
    ///                 LVGL's layout pass every scroll step.
    void push_unit_anchors(bool relayout);
    /// A card standing partly past the row's edges hides its name rather than show it cut.
    void hide_clipped_card_names();
    static void on_cards_row_scrolled(lv_event_t* e);
    static void on_system_path_size_changed(lv_event_t* e);
    void detach_widget_hooks();
    /// Publish ams_cards_compact from the measured narrowest card width.
    void publish_cards_compact(int32_t narrowest_card_w);
    /// Publish ams_cards_env_line from each card's measured width and readout.
    void publish_cards_env_line();
    static void on_env_line_size_changed(lv_event_t* e);

    /// A slot, current-slot or dryer change: resync the unit view's pages, or refresh the
    /// overview's cards on the next tick.
    void on_state_changed(const char* tag);

    // Unit view helpers
    /// Rebuild the pages from the backend and show the chosen one. @p reopen lays the screen
    /// out afresh; @p focus_unit (a position in AmsSystemInfo::units) picks that unit's page,
    /// otherwise the unit on screen stays on screen while it still has a page, and the page
    /// number is clamped when it does not. Every call repoints the screen at the chosen page
    /// through show_current_page() and redraws it.
    void sync_pages(bool reopen, int focus_unit = -1);
    /// Schedule one sync_pages(false) for the next tick, however many subjects fired.
    void request_pages_sync();
    /// Point the screen at pages_[page_]: header, spool box, path canvas, viewed unit.
    /// @p relayout rebuilds the spool box even when the unit and its slot count are unchanged.
    void show_current_page(const helix::AmsSystemInfo& info, bool relayout);
    void step_page(int delta);
    /// Drop the unit view's state and show the overview cards, without animation.
    void reset_to_overview();
    void create_detail_slots(const helix::AmsSystemInfo& info, int unit_pos);
    /// The detail slots laid out again at the size the row now gives them, kept where they can
    /// be (ams_detail_resize_slots()), else made new by create_detail_slots().
    void resize_detail_slots(const helix::AmsSystemInfo& info, int unit_pos);
    /// Lays the unit at @p unit_pos and its path out over its @p slot_count slots; a unit cut to
    /// fit its path is laid out again by resize_detail_slots().
    void lay_out_detail_slots(const helix::AmsSystemInfo& info, int unit_pos, int slot_count);
    void destroy_detail_slots();
    void update_path_canvas(const helix::AmsSystemInfo& info);
    /// Level the paging arrows with the hub box and tell the canvas how much edge to leave.
    void layout_paging_controls();
    /// Fit the page dots into their row: the nominal pitch, closing to a floor.
    void layout_page_dots();
    void scroll_current_dot_into_view();
    static void on_path_layout_changed(lv_event_t* e);
    static void on_page_dots_resized(lv_event_t* e);
    static void on_unit_view_gesture(lv_event_t* e);
    /// The unit view's lane row scrolled sideways: its path and bypass spool follow the lanes.
    static void on_lane_row_scrolled(lv_event_t* e);

    // Slot Interaction
    std::unique_ptr<helix::ui::AmsContextMenu> context_menu_; ///< Slot context menu (lazy init)

    void handle_detail_slot_tap(int global_slot_index);
    void show_detail_context_menu(int slot_index, lv_obj_t* near_widget);

    // Bypass Spool Interaction
    // The overview's overlay sits on the system path canvas, the unit view's on its own
    // path canvas; both follow the same AmsState subjects.
    helix::ui::BypassSpoolWidgets page_bypass_widgets_{};
    void update_page_bypass_widgets_position();
    void handle_bypass_click();
    void refresh_bypass_display();
    void refresh_system_bypass();
    void refresh_page_bypass();
    /// @p node is whether the bypass node belongs on the path (bypass_node_visible_for).
    void refresh_page_bypass(bool node);
    static void on_bypass_spool_clicked(lv_event_t* e);

    // Sidebar
    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;

    // Event Handling
    static void on_detail_slot_clicked(lv_event_t* e);
};

/**
 * @brief Get global AMS overview panel singleton
 */
AmsOverviewPanel& get_global_ams_overview_panel();

namespace helix::ui {
/**
 * @brief Destroy the AMS overview panel UI
 */
void destroy_ams_overview_panel_ui();

/**
 * @brief Destroy the AMS overview UI unless it is showing or @p also_keep says to
 *        keep it
 *
 * Asked before the teardown and again after its UpdateQueue drain, which can run
 * a queued open that shows the tree again.
 * @return true when the tree was deleted
 */
bool drop_hidden_overview_ui(const std::function<bool()>& also_keep = {});
} // namespace helix::ui

namespace helix::ui {
/**
 * @brief After an AMS view closes, drop the hidden AMS trees where
 *        ams_close_drops_trees() allows, asked again after each drain
 *
 * Also empties the spool render cache when a tree went. A tree showing again is
 * kept. A side band that later hosts AMS builds its own tree, so a band waiting
 * for the released one is no reason to keep it.
 */
void release_closed_ams_trees();

/// Which AMS view serves a filament system: one view per unit count.
enum class AmsView {
    Detail,   ///< A single unit: the AMS panel itself
    Overview, ///< Several units: the overview, which drills into each
};

/// The view navigate_to_ams_panel() opens, and the ultrawide side band hosts,
/// for a system described by @p info.
AmsView ams_view_for(const AmsSystemInfo& info);
} // namespace helix::ui

/**
 * @brief Navigate to AMS panel with multi-unit awareness
 *
 * If multi-unit: push overview panel
 * If single-unit: push detail panel directly (unchanged behavior)
 */
void navigate_to_ams_panel();

namespace helix::ui {
/**
 * @brief Swap the single-unit AMS panel @p panel_root for the overview, once the backend
 *        reports several units; deferred out of the observer that noticed it
 */
void hand_ams_panel_to_overview(lv_obj_t* panel_root);
} // namespace helix::ui

/**
 * @brief Open the single-unit AMS panel: drop a hidden overview, build under the
 *        loading pill when there is no cached panel, register and push
 *
 * Every entry point that shows the AMS panel goes through this.
 */
namespace helix::ui {
void open_ams_detail_panel();
} // namespace helix::ui
