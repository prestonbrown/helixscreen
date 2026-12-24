// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_edit_overlay.h"
#include "ui_ams_loading_error_modal.h"
#include "ui_ams_selector_menu.h"
#include "ui_ams_sidebar.h"
#include "ui_bypass_spool_widget.h"
#include "ui_panel_base.h"
#include "ui_widget_ref.h"

#include "ams_standing_fault.h"
#include "ams_state.h"
#include "ams_types.h" // For SlotInfo
#include "async_lifetime_guard.h"
#include "core/observer_guard.h"
#include "memory_utils.h"

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

/**
 * @file ui_panel_ams.h
 * @brief AMS/Multi-filament panel - slot visualization and operations
 *
 * Displays a Bambu-inspired visualization of multi-filament units (Happy Hare, AFC)
 * with colored slots, status indicators, and load/unload operations.
 *
 * ## UI Layout (480x800 primary target):
 * ```
 * ┌─────────────────────────────────────────┐
 * │ header_bar: "Multi-Filament"            │
 * ├─────────────────────────────────────────┤
 * │  ┌──────┐ ┌──────┐ ┌──────┐ ┌──────┐   │
 * │  │ Slot │ │ Slot │ │ Slot │ │ Slot │   │
 * │  │  0   │ │  1   │ │  2   │ │  3   │   │
 * │  └──────┘ └──────┘ └──────┘ └──────┘   │
 * │                                         │
 * │  [Status: Idle / Loading / etc.]        │
 * │                                         │
 * │  [Action buttons: Unload, Home, etc.]   │
 * └─────────────────────────────────────────┘
 * ```
 *
 * ## Reactive Bindings:
 * - Slot colors: `ams_slot_N_color` (int, RGB packed)
 * - Slot status: `ams_slot_N_status` (int, SlotStatus enum)
 * - Current slot: `ams_current_slot` (int, -1 if none)
 * - Action: `ams_action` (int, AmsAction enum)
 * - Action detail: `ams_action_detail` (string)
 *
 * @see AmsState for subject definitions
 * @see AmsBackend for backend operations
 */
namespace helix::ui {
/**
 * @brief Does closing the AMS view drop its hidden trees?
 *
 * Only on a board that gives closed trees back (@p keep_trees false), and only
 * while nothing still works on them: no operation holding the system
 * (ams_action_holds_system()) and no modal open, which may be one of the panel's
 * own dialogs. A close that keeps them leaves them to the next close or to
 * memory pressure.
 */
constexpr bool ams_close_drops_trees(bool keep_trees, AmsAction action, bool modal_open) {
    return !keep_trees && !ams_action_holds_system(action) && !modal_open;
}
} // namespace helix::ui

namespace helix {
class AmsPanelTestAccess;
}

class AmsPanel : public PanelBase {
    friend class helix::AmsPanelTestAccess;

  public:
    /**
     * @brief Construct AMS panel with dependencies
     * @param printer_state Reference to global helix::PrinterState
     * @param api Pointer to IMoonrakerAPI (may be nullptr)
     */
    AmsPanel(helix::PrinterState& printer_state, helix::IMoonrakerAPI* api);
    ~AmsPanel() override;

    // PanelBase Interface

    void init_subjects() override;
    void setup(lv_obj_t* panel, lv_obj_t* parent_screen) override;
    void on_activate() override;
    void on_deactivating(DeactivateReason reason) override;
    /// Hosted in a side band, deactivating only pauses polling and path
    /// animations, which on_activate() restarts; an open slot or selector menu
    /// would be lost. Open as an overlay it holds the rebuild: rebuild() keeps a
    /// tree that is showing, and the held rebuild drops it once it closes.
    [[nodiscard]] bool rebuild_safe() const override;

    /// Whether THIS panel currently holds a SpoolmanManager polling reference.
    ///
    /// on_activate() can fire more than once for a single visit (observed twice
    /// per return to the AMS panel on the .112 BoxTurtle), while on_deactivate()
    /// fires once — so unguarded start/stop calls leaked a reference every visit
    /// and the poll refcount climbed 1→7 across one session, leaving the weight
    /// poll timer running forever. This keeps the panel's contribution to the
    /// refcount at exactly 0 or 1 no matter how often either hook runs.
    bool holds_poll_ref_ = false;

    [[nodiscard]] const char* get_name() const override {
        return "AMS Panel";
    }

    /// The unit canvas and filament path drawing scale to the width.
    [[nodiscard]] bool uses_full_content_width() const override {
        return true;
    }

    /// Filament management is a place users park, not a tool they dip into —
    /// full width, and its drill-downs (edit spool, environment, device
    /// operations) inherit that. Declared here rather than at the push sites
    /// because this panel is reachable from Home, the Printer Manager overlay
    /// and the AMS Overview. #1178
    [[nodiscard]] bool is_destination() const override {
        return true;
    }

    [[nodiscard]] const char* get_xml_component_name() const override {
        return "ams_panel";
    }

    // Public API

    /**
     * @brief Get the root panel object
     * @return Panel widget, or nullptr if not setup
     */
    [[nodiscard]] lv_obj_t* get_panel() const {
        return panel_;
    }

    /**
     * @brief Whether the filament loading-error dialog is currently on screen
     */
    [[nodiscard]] bool is_error_modal_visible() const {
        return error_modal_ && error_modal_->is_visible();
    }

    /**
     * @brief Refresh slot display from backend state
     *
     * Call this after backend operations complete to update UI.
     * Normally handled automatically via AmsState observer callbacks.
     */
    void refresh_slots();

    /**
     * @brief Clear internal panel reference before UI destruction
     *
     * Called by destroy_ams_panel_ui() before deleting the LVGL object.
     * Clears panel_, slot_widgets_, and other widget references to prevent
     * dangling pointers.
     */
    void clear_panel_reference();

    /// The overlay was closed. Stops and frees what only an open panel needs; where
    /// keeps_closed_trees() holds, the widget tree stays, so the next open shows it
    /// without a rebuild.
    void on_closed();

    /// The close callback every open registers: runs on_closed() on the instance.
    static void run_close();

    /// Whether a close leaves the hidden AMS trees built: this host's
    /// MemoryInfo::keeps_closed_ui_trees(), read when asked.
    static bool keeps_closed_trees();

    /// A hidden cached tree is dropped instead of rebuilt: the next open builds
    /// it from the re-registered component. A shown panel is left alone.
    bool rebuild() override;

  private:
    /// Where keeps_closed_trees() reads system memory. A function pointer so a
    /// test can stand in a small board.
    static helix::MemoryInfo (*memory_info_source_)();

    /// Heat glow and the loading-error dialog for an AMS action.
    void apply_action(int action_int, int prev_action);

    // Slot Management

    static constexpr int kMaxVisibleSlots = kAmsDetailMaxSlots; ///< Max slots displayed
    helix::ui::WidgetRef slot_widgets_[kMaxVisibleSlots];
    lv_obj_t* label_widgets_[kMaxVisibleSlots] = {nullptr}; ///< Separate label layer for z-order
    AmsDetailWidgets detail_widgets_;                       ///< Shared component widget pointers

    // Extracted UI Modules

    std::unique_ptr<helix::ui::AmsContextMenu> context_menu_;      ///< Slot context menu
    std::unique_ptr<helix::ui::AmsSelectorMenu> selector_menu_;    ///< Selector/hub context menu
    std::unique_ptr<helix::ui::AmsLoadingErrorModal> error_modal_; ///< Loading error modal
    std::unique_ptr<helix::ui::AmsOperationSidebar> sidebar_;      ///< Shared sidebar component

    /// Cooldown after user dismissal to prevent immediate re-trigger from stale AFC state
    std::chrono::steady_clock::time_point error_modal_dismiss_time_{};

    /// Last observed AmsAction, -1 until the action observer's first tick.
    /// Lets that observer act on the ERROR -> non-ERROR *edge*; -1 can never
    /// compare equal to ERROR, so the first tick is a baseline, not a
    /// transition.
    int prev_ams_action_ = -1;

    /// Last observed helix::PrintJobState, -1 until the print-state observer's
    /// first tick (which is a baseline, not a transition). The error dialog is
    /// dismissed only on the edge INTO PRINTING — a level check would hide an
    /// error raised mid-print the instant it appeared.
    int prev_print_state_ = -1;

    // Observers (RAII cleanup via ObserverGuard)

    ObserverGuard slots_version_observer_;
    ObserverGuard action_observer_;
    ObserverGuard current_slot_observer_;
    ObserverGuard slot_count_observer_;
    ObserverGuard path_segment_observer_;
    ObserverGuard path_topology_observer_;
    ObserverGuard path_lane_motion_observer_;
    ObserverGuard path_bowden_progress_observer_;
#if HELIX_HAS_PATH_SENSORS
    ObserverGuard path_sensors_observer_;
#endif
    ObserverGuard buffer_present_observer_;
    ObserverGuard buffer_slider_observer_;
    ObserverGuard buffer_bias_observer_;
    ObserverGuard buffer_status_observer_;
    ObserverGuard buffer_gauge_observer_;
    /// Per-slot LIVE path observers: each lane's filament path-segment and
    /// toolhead-present subjects. When a slot's sensor flips (push/pull filament),
    /// these fire and redraw that lane's path in real time. Static-array subjects
    /// (singleton lifetime) — no SubjectLifetime token needed.
    std::vector<ObserverGuard> slot_path_observers_;
    ObserverGuard print_state_observer_;    ///< Dismisses a stale error dialog when a print resumes
    ObserverGuard external_spool_observer_; ///< Reactive updates when external spool color changes
    ObserverGuard
        supports_bypass_observer_;         ///< Bypass node appears/disappears with backend support
    ObserverGuard bypass_active_observer_; ///< Active ring follows bypass engage/disengage
    ObserverGuard filament_loaded_observer_;    ///< Bypass path follows the toolhead sensor
    ObserverGuard always_show_bypass_observer_; ///< Node follows the always-show setting
    bool slot_creation_pending_ = false;        ///< Coalesces rapid slot count changes
    /// The picks that took effect (helix::ui::unit_art_effective_picks) when the slots were laid
    /// out: a change lays them out again, since the drawing decides where the spools stand.
    std::map<std::string, std::string> laid_out_drawings_;
    /// helix::ui::lane_tools_layout_key() when the slots were laid out.
    std::string laid_out_lane_tools_;
    bool open_ = false; ///< Pushed and not yet closed; a closed panel's observers wait
    /// Opened while the backend reported one unit. A backend that reports its units one at a
    /// time (multiACE's ACEs arrive after the SnapSwap) can turn that into several while the
    /// panel is up, and several units belong on the overview.
    bool opened_single_unit_ = false;
    bool overview_handoff_queued_ = false;
    /// Hands the panel to the overview once the units it was opened for have become several.
    void hand_off_if_multi_unit(const helix::AmsSystemInfo& info);
    /// Whether the user's unit drawings differ from those the slots were laid out for.
    [[nodiscard]] bool drawings_changed(const helix::AmsSystemInfo& info) const;
    bool path_update_pending_ = false; ///< Coalesces rapid path state changes

    // Dynamic Slot State

    int current_slot_count_ = 0; ///< Number of slots currently created
    static constexpr int kMaxRelayoutPasses = helix::ui::kAmsDetailMaxRelayoutPasses;
    /// How deep create_slots() / resize_slots() are in laying a too-tall unit out again.
    int relayout_passes_ = 0;
    bool relayout_pending_ = false; ///< a relayout_if_capped() pass is queued
    lv_obj_t* slot_grid_ = nullptr; ///< Container for dynamically created slots
    helix::ui::WidgetRef lane_row_; ///< slot_grid_'s parent, the row the lanes scroll in

    // Filament Path Canvas

    helix::ui::WidgetRef path_canvas_; ///< Filament path visualization widget

    // Bypass Spool Holder (overlay on path canvas)
    //
    // Owned via the shared BypassSpoolWidgets helper so the Multi-Filament panel
    // and Multi-Filament Overview panel share one source of truth for the spool
    // box + "Bypass" + material labels. Geometry differs per canvas; we just
    // call set_position with the right (cx, cy).
    helix::ui::BypassSpoolWidgets bypass_widgets_{};

    static void on_path_canvas_size_changed(lv_event_t* e);
    /// The lanes' row scrolled sideways: the path, the bypass spool and the endless-spool
    /// arrows follow the lanes in view.
    static void on_lane_row_scrolled(lv_event_t* e);
    void detach_path_canvas_hooks();

    // Setup Helpers

    void setup_slots();
    void setup_path_canvas();
    void update_path_canvas_from_backend();
    /// When setting the path up capped the drawn unit's spools (@p capped), lays the slots out
    /// again at that size, once the caller's callback has returned.
    void relayout_if_capped(bool capped);
    /// (Re)wire per-slot LIVE path observers for the current slot count (Task 1).
    void setup_slot_path_observers(int slot_count);
    void setup_bypass_spool();
    void update_bypass_spool_position();
    void update_bypass_spool_from_state();
    /// Bypass support, its state or its always-show setting changed: the path takes the new
    /// bypass layout, then the spool is placed on it.
    void sync_bypass_path();

    /**
     * @brief Create slot widgets dynamically based on slot count
     * @param count Number of slots to create (0 to max 8)
     *
     * Deletes existing slots and creates new ones. Uses lv_xml_create()
     * to instantiate ams_slot C++ widgets, then sets their slot_index.
     */
    void create_slots(int count);

    /// The slots create_slots() made, laid out again at the size the row now gives them; made
    /// new (create_slots()) where they cannot be (ams_detail_resize_slots()).
    void resize_slots(int count);

    /// The path lays its lanes out at @p layout's slot width and overlap.
    void set_path_slot_layout(const AmsSlotLayout& layout);

    /// Lays the unit and its path out over the @p slot_count slots standing; a unit cut to fit
    /// its path is laid out again by resize_slots(@p count).
    void lay_out_slots(int slot_count, int count);

    // Slot Count Observer
    // on_slot_count_changed migrated to lambda observer factory

    // UI Update Handlers

    void update_slot_colors();
    void update_current_slot_highlight(int slot_index);

    // Event Callbacks (static trampolines)

    static void on_slot_clicked(lv_event_t* e);

    // Observer Callbacks
    // All observer callbacks migrated to lambda observer factory in init_subjects()

    // Path Canvas Callbacks

    static void on_path_slot_clicked(int slot_index, void* user_data);
    static void on_path_toolhead_clicked(int slot_index, void* user_data);
    static void on_path_hub_clicked_thunk(lv_point_t click_pt, void* user_data);
    static void on_bypass_spool_clicked(void* user_data);

    /**
     * @brief Handle a tap on the selector/hub box in the path canvas.
     *
     * Opens the Happy Hare selector context menu (selector-only backends).
     */
    void on_path_hub_clicked(lv_point_t click_pt);

    /**
     * @brief Handle click on bypass spool box in path canvas
     *
     * Opens the edit modal for the external spool (slot_index -2).
     */
    void handle_bypass_spool_click();

    static void on_buffer_clicked(void* user_data);
#if HELIX_HAS_PATH_SENSORS
    /// The "!" beside a sensor that contradicts the path: opens the path sensors readout.
    static void on_sensor_mark_clicked(void* user_data);
#endif
    void handle_buffer_click();

    // Spoolman Integration

    void sync_spoolman_active_spool();

    // UI Module Helpers (internal, show modals with callbacks)

    void show_context_menu(int slot_index, lv_obj_t* near_widget,
                           std::optional<lv_point_t> tap = std::nullopt);
    void show_loading_error_modal();

    /**
     * @brief Take the loading-error dialog down without running its dismiss callback
     *
     * For dismissals the user did not initiate. No-op when the dialog is not up.
     *
     * @param reason Logged so the field can tell the two triggers apart
     */
    void dismiss_error_modal_silently(const char* reason);

    // Action Handlers (public for XML event callbacks)
  public:
    void handle_slot_tap(int slot_index);
};

/**
 * @brief Register the AMS custom widgets, callbacks and XML components (idempotent)
 *
 * The lazy registration get_global_ams_panel() runs on first use. Exposed so a
 * test that builds `ams_panel` (or any component nested in it) through
 * lv_xml_create() registers exactly what production registers, instead of
 * maintaining a second list that silently drifts.
 */
void ensure_ams_widgets_registered();

/**
 * @brief Get global AMS panel singleton
 *
 * Creates the panel on first call, returns cached instance thereafter.
 * Panel is lazily initialized - widgets registered and XML created on first access.
 *
 * @return Reference to global AmsPanel instance
 */
AmsPanel& get_global_ams_panel();

/**
 * @brief Get the global AMS panel only if it already exists
 *
 * Never constructs the panel or its UI, unlike get_global_ams_panel(). For
 * callers that merely interrogate panel state (e.g. "is the loading-error
 * dialog on screen?") and must not build the whole AMS UI as a side effect of
 * asking.
 *
 * @return Pointer to the global AmsPanel, or nullptr if none has been created
 */
AmsPanel* get_existing_ams_panel();

namespace helix::ui {
/**
 * @brief Destroy the AMS panel UI to free memory
 *
 * Deletes the LVGL panel object and canvas buffers. The C++ AmsPanel
 * object and widget registrations remain for quick recreation.
 */
void destroy_ams_panel_ui();

/**
 * @brief Destroy the AMS panel UI unless it is showing or @p also_keep says to
 *        keep it
 *
 * Asked before the teardown and again after its UpdateQueue drain, which can run
 * a queued open that shows the tree again.
 * @return true when the tree was deleted
 */
bool drop_hidden_ams_panel_ui(const std::function<bool()>& also_keep = {});
} // namespace helix::ui

namespace helix::ui {

/**
 * @brief Show the filament-error dialog: @p message with AFC's position diagram
 *        drawn as a graphic, and a dismissal that clears the backend's fault
 *        for @p slot after running @p on_dismissed
 *
 * Shared by the AMS panel and AmsStandingFaultDialog.
 */
void show_ams_error_dialog(AmsLoadingErrorModal& modal, lv_obj_t* parent,
                           const std::string& message, int slot, std::function<void()> on_dismissed,
                           AmsLoadingErrorModal::RetryCallback retry);

/**
 * @brief The firmware's stand-in for AmsErrorBridge: raises the filament-error
 *        dialog for a fault standing while the print is paused or no print
 *        runs (StandingFaultTrigger), whether or not the AMS panel is open
 *
 * The detail is AmsState::standing_fault()'s, told by the fault's cause. Retry
 * opens the AMS panel, where the load is retried. The dialog closes on its own
 * when the fault clears or a print runs.
 */
class AmsStandingFaultDialog {
  public:
    explicit AmsStandingFaultDialog(PrinterState& printer);

    [[nodiscard]] bool is_visible() const {
        return modal_ && modal_->is_visible();
    }

  private:
    void evaluate();

    PrinterState& printer_;
    StandingFaultTrigger trigger_;
    std::unique_ptr<AmsLoadingErrorModal> modal_;
    ObserverGuard action_observer_;
    ObserverGuard print_state_observer_;
    ObserverGuard stop_reason_observer_;
};

/// Builds the process-wide AmsStandingFaultDialog. Firmware startup only: the
/// desktop raises these faults through AmsErrorBridge's recovery dialog.
void init_ams_standing_fault_dialog();

} // namespace helix::ui
