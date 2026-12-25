// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_ams_context_menu.h"
#include "ui_ams_slot_layout.h"
#include "ui_insert_notice.h"
#include "ui_widget_ref.h"

#include "ams_error.h"
#include "ams_tray_projection.h"
#include "ams_types.h"
#include "lvgl/lvgl.h"

#include <functional>

/**
 * @file ui_ams_detail.h
 * @brief Shared helper functions for AMS spool grid rendering
 *
 * Eliminates duplication between AmsPanel and AmsOverviewPanel.
 * Both panels embed an <ams_unit_detail/> XML component and call
 * these free functions to manage slot creation, tray sizing,
 * label management, and path canvas setup.
 */

/// Maximum slots supported in a single detail view
static constexpr int kAmsDetailMaxSlots = helix::kAmsMaxSlots;
/// How many times a unit view lays a unit out again to fit its path: the fit can step the unit
/// down through several sizes. The AMS panel and the overview's unit pages share it.
namespace helix::ui {
inline constexpr int kAmsDetailMaxRelayoutPasses = 4;
struct BypassSpoolWidgets;
} // namespace helix::ui

/// Widget pointers resolved from an ams_unit_detail component
struct AmsDetailWidgets {
    lv_obj_t* root = nullptr;          ///< The ams_unit_detail root object
    lv_obj_t* slot_grid = nullptr;     ///< Flex row container for ams_slot widgets
    lv_obj_t* slot_tray = nullptr;     ///< Visual "holder" in front of spool bottoms
    lv_obj_t* labels_layer = nullptr;  ///< Overlay for material labels (5+ slots)
    lv_obj_t* badge_layer = nullptr;   ///< Overlay for slot badges (in front of tray)
    lv_obj_t* env_indicator = nullptr; ///< Environment chip (temp/humidity) on the lid
};

/**
 * @brief Resolve child widget pointers from an ams_unit_detail root
 * @param root The ams_unit_detail object (from lv_obj_find_by_name or lv_xml_create)
 * @return Populated AmsDetailWidgets (members may be nullptr if not found)
 */
AmsDetailWidgets ams_detail_find_widgets(lv_obj_t* root);

/**
 * @brief Create slot widgets in the grid from backend data
 *
 * Clears existing slots, creates new ams_slot widgets via XML, applies
 * layout sizing (width, overlap), and wires click handlers.
 *
 * @param w           Widget pointers from ams_detail_find_widgets()
 * @param slot_widgets Output array of created slot widget pointers
 * @param max_slots   Size of slot_widgets array (use kAmsDetailMaxSlots)
 * @param unit_index  Backend unit index (-1 = whole backend for single-unit panels)
 * @param click_cb    Per-slot click callback (panel-specific)
 * @param user_data   User data for click callback (typically panel pointer)
 * @return Number of slots created, and populated AmsSlotLayout via out param
 */
struct AmsDetailSlotResult {
    int slot_count = 0;
    AmsSlotLayout layout;
};

AmsDetailSlotResult ams_detail_create_slots(AmsDetailWidgets& w,
                                            helix::ui::WidgetRef slot_widgets[], int max_slots,
                                            int unit_index, lv_event_cb_t click_cb,
                                            void* user_data);

/**
 * @brief Destroy all slot widgets in the grid
 * @param w           Widget pointers
 * @param slot_widgets Array of slot widget pointers to clear
 * @param slot_count  Number of slots to destroy (reset to 0)
 */
void ams_detail_destroy_slots(AmsDetailWidgets& w, helix::ui::WidgetRef slot_widgets[],
                              int& slot_count);

namespace helix::ui {
/**
 * @brief Lay the row's slots out again at the size the view now gives them, keeping the slots
 *
 * The slots ams_detail_create_slots() made for @p unit_index, their labels and badges already
 * on their layers, take the row's spool size again (a unit cut to fit its path takes a smaller
 * one) without being made again. A slot_count of 0 in the result means the row must be made
 * new: another unit or lane count, a missing slot, or a row of two spool rows.
 */
AmsDetailSlotResult ams_detail_resize_slots(AmsDetailWidgets& w, WidgetRef slot_widgets[],
                                            int slot_count, int unit_index);

/**
 * @brief Hold, or release, the pressed look on a slot whose menu is open
 *
 * While its lane menu is up the slot keeps what a touch shows: the press wash
 * (LV_STATE_CHECKED, styled in ams_slot_view.xml), the dimmed spool and, over a
 * drawn unit, the lit lane. A release of the touch that opened the menu leaves
 * it standing.
 */
void ams_detail_mark_slot_menu(lv_obj_t* slot, bool open);
} // namespace helix::ui

/**
 * @brief Size tray to 1/4 of slot grid height (minimum 20px) with 3D box effect
 *
 * No box is drawn in flat spool style or for a unit with no housing; the
 * environment pill then stands beside the spools.
 * @param w Widget pointers — uses slot_grid height and positions slot_tray
 */
void ams_detail_update_tray(AmsDetailWidgets& w,
                            const helix::ui::WidgetRef slot_widgets[] = nullptr, int slot_count = 0,
                            int unit_index = -1);

/**
 * @brief Lays the tray over a unit's slots and the path @p canvas under it; a unit too tall
 * for its path is laid out again at the size that fits.
 *
 * Runs ams_detail_update_tray(), then ams_detail_sync_lane_entry(); when that resized the unit
 * (the drawing scales with its spools only roughly, so it may take a few passes) it calls
 * @p relayout, which lays the slots out again and so comes back here, while @p passes, the
 * depth of that recursion, stays under kAmsDetailMaxRelayoutPasses.
 * @return true when @p relayout ran: the caller's own pass is superseded.
 */
namespace helix::ui {
bool ams_detail_lay_out_unit(AmsDetailWidgets& w, const WidgetRef slot_widgets[], int slot_count,
                             int unit_index, lv_obj_t* canvas, int& passes,
                             const std::function<void()>& relayout);
} // namespace helix::ui

/**
 * @brief Move material labels to overlay layer for 5+ overlapping slots
 * @param w           Widget pointers
 * @param slot_widgets Array of slot widget pointers
 * @param slot_count  Number of active slots
 * @param layout      Slot layout (width + overlap) from create_slots result
 */
void ams_detail_update_labels(AmsDetailWidgets& w, helix::ui::WidgetRef slot_widgets[],
                              int slot_count, const AmsSlotLayout& layout);

/**
 * @brief Move slot badges to overlay layer so they render in front of the tray
 * @param w           Widget pointers
 * @param slot_widgets Array of slot widget pointers
 * @param slot_count  Number of active slots
 * @param layout      Slot layout (width + overlap) from create_slots result
 */
void ams_detail_update_badges(AmsDetailWidgets& w, helix::ui::WidgetRef slot_widgets[],
                              int slot_count, const AmsSlotLayout& layout);

/**
 * @brief Configure a path canvas from backend state
 *
 * Sets slot count, topology, active slot, filament segments, colors,
 * slot sizing, and Voron toolhead mode.
 *
 * @param canvas     The filament_path_canvas widget
 * @param slot_grid  The slot grid (for sizing sync) — may be nullptr
 * @param unit_index Backend unit index (-1 = whole backend)
 * @return true when the drawn unit is too tall for the path below it and its spools were
 *         capped (ams_detail_sync_lane_entry()): the caller lays its slots out again.
 */
bool ams_detail_setup_path_canvas(lv_obj_t* canvas, lv_obj_t* slot_grid, int unit_index);

/// The same, for a caller that already holds the system info it just read from @p backend.
// NAMESPACE_OK: an overload of the global three-argument ams_detail_setup_path_canvas
bool ams_detail_setup_path_canvas(lv_obj_t* canvas, lv_obj_t* slot_grid, int unit_index,
                                  const helix::AmsBackend* backend,
                                  const helix::AmsSystemInfo& info);

/**
 * @brief Pre-show environment indicator if backend has environment sensors
 *
 * The chip floats on the lid and takes no row width; ams_detail_update_tray()
 * places it once the box is laid out.
 *
 * Also selects which unit's env indicator subjects the statically-embedded
 * detail-view indicator mirrors (see AmsState::set_detail_env_unit) and
 * stamps the unit onto the indicator's user_data for click routing.
 *
 * @param w Widget pointers from ams_detail_find_widgets()
 * @param unit_index Unit whose env state to show; -1 (whole/single-unit) maps to unit 0
 */
void ams_detail_pre_show_env_indicator(AmsDetailWidgets& w, int unit_index);

namespace helix {
namespace ui {

/// Whether the system's filament error (@p error) belongs to the view of @p unit_index
/// (the all-units view is every unit's): the loaded lane is in the unit, or with
/// none loaded, its hub reads the strand a hub error names, the error is at the toolhead
/// (every view draws it), or one of its slots reports an error.
bool ams_detail_error_in_view(const AmsSystemInfo& info, int unit_index,
                              PathSegment error = PathSegment::NONE);

/// How much of the bowden the path draws filled from the hub (0-100), -1 for none: the
/// firmware's @p progress during a load or unload. Happy Hare's bowden_progress is already
/// the share holding filament either way: it counts down on an unload.
int ams_detail_bowden_fill(AmsAction action, int progress);

/// Tell the path canvas where the spool box's front edge is, so its lanes enter
/// there. Call after ams_detail_update_tray(); no box leaves the canvas's own
/// entry row.
///
/// Under a drawn unit the path needs its full-size height
/// (ui_filament_path_canvas_required_height()). A path of fixed height (portrait) grows to it;
/// where the diagram then runs past what is on screen, or a path that fills the column is
/// short of it, the unit must shrink: the spool size that fits is recorded for this unit and
/// screen, and true asks the caller to lay the unit out again. False when it fits.
bool ams_detail_sync_lane_entry(lv_obj_t* canvas, lv_obj_t* slot_grid);

/// Place the unit view's bypass spool on @p canvas's merge line. Beside a drawn unit it is drawn
/// as large as the unit's spools, as far as the room right of the unit allows, and moved right
/// to clear the unit; then the environment pill rises clear of it. A hidden spool gives the
/// canvas back its default spot.
void ams_detail_place_bypass_spool(lv_obj_t* canvas, BypassSpoolWidgets& w);

/// The unit view's environment pill rises clear of the bypass spool overlay beside @p canvas,
/// or back to its place when the overlay no longer reaches it. The owner of the overlay calls
/// it after moving or changing it.
void ams_detail_keep_env_pill_clear(lv_obj_t* canvas);

/// Slot sizing for the detail view: in a box, spools stand at the tray pitch
/// (ams_tray_projection.h) instead of spreading across the width.
AmsSlotLayout ams_detail_slot_layout(int32_t available_width, int slot_count);

/// Spool size for the detail view. A drawn unit's spools grow until the unit fills
/// @p available_width, up to a fifth of the screen's shorter side so the filament path
/// keeps its room below (in portrait the diagram shares the height with the sidebar);
/// flat spools keep the ams_slot_spool_size token.
int32_t ams_detail_spool_size(int32_t available_width, int slot_count);

/// Whether a unit reports temperature, humidity or a dryer, which means it is closed up.
bool unit_reports_climate(int unit_index);

/// The unit whose drawing stands at screen point @p point of the unit view @p pressed is part
/// of (the drawing, its slots or their row), -1 where no drawing does: a long press there
/// opens the unit's Colors rows.
int ams_detail_drawn_unit_at(lv_obj_t* pressed, lv_point_t point);
/// The unit view's long press (on_ams_unit_view_long_pressed): opens the Colors rows of the
/// unit drawn under the finger (ams_detail_drawn_unit_at), and then the press ends in no tap.
void ams_detail_view_long_pressed_cb(lv_event_t* e);

/// The box, lid and lane lids the last ams_detail_update_tray() laid out,
/// relative to the slot_container. False when no box is drawn.
bool ams_detail_tray_geometry(tray::TrayBox& box, tray::LidMode& lid, float& lid_height,
                              float& lane_half_width);
/// What the path canvas's buffer box draws for one view.
struct BufferBoxState {
    bool present = false;
    int state = 0;             ///< Coil shape: 0 neutral, 1 compressed, 2 tension
    const char* label = "BUF"; ///< "FPS" for a filament pressure sensor
    /// ClogMeterStatus: the AFC fault distance or the buffer bands, worse wins;
    /// -1 for a pressure reading with nothing to judge it against (no set
    /// point, or a one-sided gauge inside its rails), which draws untinted.
    int fault = 0;
    float bias = -2.0f; ///< The reading's bias, or -2 with none (a one-sided gauge has no bias)
};

/// The buffer box for @p unit_index; -1 is the whole-backend view, which shows
/// the system-level reading (buffer_reading(info, -1)).
BufferBoxState ams_detail_buffer_box(const AmsSystemInfo& info, int unit_index);

/// A unit's lane whose filament has gone furthest along its path; global -1 when none has any.
struct UnitLane {
    int global = -1;
    PathSegment segment = PathSegment::NONE;
    uint32_t color = 0;
};
UnitLane unit_furthest_lane(const AmsBackend& backend, const AmsUnit& unit);

/**
 * @brief Disable the slot widgets of bays in an absent unit, enable the rest
 *
 * Runs on every slot refresh: a box leaving or rejoining the chain changes no
 * slot count, so no rebuild would otherwise pick it up.
 */
void ams_detail_sync_slot_states(helix::ui::WidgetRef slot_widgets[], int slot_count);

/// The same, for a caller that already holds the system info.
void ams_detail_sync_slot_states(helix::ui::WidgetRef slot_widgets[], int slot_count,
                                 const AmsSystemInfo& info);

/**
 * @brief Dispatch the context-menu actions that are pure backend calls
 *
 * AmsPanel and AmsOverviewPanel both route their slot menus through this, so
 * neither can swallow one of these actions in its own `default:`
 * (prestonbrown/helixscreen#1258).
 *
 * These actions need nothing from the owning panel except the path canvas,
 * so they live here rather than in either panel. Panel-specific actions (EDIT,
 * SPOOLMAN, SCAN_QR, LOAD/UNLOAD's sidebar routing) stay with their panel —
 * they open panel-owned modals and have no single shared form.
 *
 * @param action      Menu action to dispatch
 * @param slot        Slot index the menu was opened for
 * An accepted EJECT on a unit that keeps the strand
 * (AmsUnit::unload_leaves_strand_gripped) offers the hand pull-out step
 * (AmsLanePullOutModal::offer_after_unload()).
 *
 * @param action      Menu action to dispatch
 * @param slot        Slot index the menu was opened for
 * @param path_canvas Filament path canvas to flip into eject mode, or nullptr
 * @param load_back   The lane menu's Load, for the pull-out prompt's Load It Back
 * @return true if @p action was handled here; false if the caller must handle it
 */
bool ams_dispatch_backend_action(AmsContextMenu::MenuAction action, int slot, lv_obj_t* path_canvas,
                                 std::function<void(int slot)> load_back = {});

/// Why @p slot's spool cannot be cleared now, "" when it can: a print draws from the lane, or
/// the filament system refuses.
std::string clear_slot_refusal(int slot);

/// One clear between its write and the printer's confirmation.
struct SlotClear {
    int slot = -1;
    SlotInfo original; ///< the lane as it was
    SlotInfo cleared;  ///< what was written
};

/// Commit @p slot empty: its record, its spool link and the server's active spool. The caller
/// waits for the write to land, then calls finish_slot_clear(). Not for the external spool,
/// which AmsState::clear_external_spool() clears.
AmsError start_slot_clear(int slot, SlotClear& clear);

/// The clear landed: drop the lane's own record and say it is clear.
void finish_slot_clear(const SlotClear& clear);

/**
 * @brief Clear @p slot's spool at once, the way the lane menus' Clear does.
 *
 * start_slot_clear() and finish_slot_clear() without waiting for the printer.
 * A refusal shows as a toast.
 *
 * @param record_only drop HelixScreen's record and leave what the firmware
 *        holds (AmsState::drop_slot_record())
 * @return true when the lane's record was cleared (fully, or partly with the
 *         error already shown), false when nothing was cleared
 */
bool clear_slot_spool(int slot, bool record_only = false);

} // namespace ui
} // namespace helix
