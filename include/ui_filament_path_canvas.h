// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_unit_shell.h"

#include <string>
#include <vector>

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl/lvgl.h"

/**
 * @file ui_filament_path_canvas.h
 * @brief Filament path visualization widget for AMS panel
 *
 * Draws a schematic view of the filament path from spool storage through
 * hub/selector to the nozzle. Supports both Happy Hare (linear/selector)
 * and AFC (hub/merger) topologies.
 *
 * Visual layout (vertical, top to bottom):
 *   - Entry points at top (one per slot, connecting to ams_slot widgets)
 *   - Prep sensors (AFC) or slot markers
 *   - Lane/slot lines converging to center
 *   - Hub/Selector box
 *   - Output tube
 *   - Toolhead sensor
 *   - Nozzle at bottom
 *
 * Visual states:
 *   - Idle lane: Thin gray dashed line
 *   - Available: Thin gray solid line
 *   - Active/loaded: Thick line in filament color
 *   - Loading: Animated gradient moving downward
 *   - Unloading: Animated gradient moving upward
 *   - Error segment: Thick red pulsing line
 *
 * The widget works alongside existing ams_slot widgets - the slots show
 * individual filament colors/status, while this shows the path routing.
 *
 * XML usage:
 * @code{.xml}
 * <filament_path_canvas name="path_view"
 *                       width="100%" height="200"
 *                       topology="hub"
 *                       slot_count="4"
 *                       active_slot="2"/>
 * @endcode
 *
 * XML attributes:
 *   - topology: "linear" (Happy Hare) or "hub" (AFC) - default "hub"
 *   - slot_count: Number of slots (1 to helix::kAmsMaxSlots) - default 4
 *   - active_slot: Currently active slot (-1 = none) - default -1
 *   - filament_segment: Current position (0-7, PathSegment enum)
 *   - error_segment: Error location (0-7, PathSegment enum, 0=none)
 *   - anim_progress: Animation progress 0-100
 *   - filament_color: Active filament color (0xRRGGBB)
 *   - faceted_toolhead: "true" for Stealthburner style, "false" for Bambu style (default)
 *     Also accepts "stealthburner", "a4t", or "default" for explicit style selection
 */

/**
 * @brief Register the filament_path_canvas widget with LVGL's XML system
 *
 * Must be called AFTER AmsState::init_subjects() and BEFORE any XML files
 * using <filament_path_canvas> are registered.
 */
void ui_filament_path_canvas_register(void);

/**
 * @brief Create a filament path canvas widget programmatically
 *
 * @param parent Parent LVGL object
 * @return Created widget or NULL on failure
 */
lv_obj_t* ui_filament_path_canvas_create(lv_obj_t* parent);

/**
 * @brief Set the path topology (LINEAR or HUB)
 *
 * @param obj The filament_path_canvas widget
 * @param topology 0=LINEAR (selector), 1=HUB (merger)
 */
void ui_filament_path_canvas_set_topology(lv_obj_t* obj, int topology);

/**
 * @brief Place the hub directly above the toolhead (short shared segment).
 *
 * For systems whose combiner/hub mounts on the print head: the merge box
 * is drawn just above the toolhead and each lane's tube runs the full
 * height to it, so the only shared path is the short stub into the nozzle.
 * Default placement (false) keeps the hub mid-canvas with a long shared
 * run, which is the honest shape for a mid-machine merge unit.
 */
void ui_filament_path_canvas_set_hub_on_toolhead(lv_obj_t* obj, bool on_toolhead);

/// Draw the unit's on-head selector as a fixed block with one port per lane.
void ui_filament_path_canvas_set_port_block(lv_obj_t* obj, bool port_block);

/// Draw @p unit_id's head-on art: in the LINEAR selector bar's place, or as a pass-through unit
/// above a hub. @p has_carriage says the art has a carriage layer that rides to the active gate.
/// nullptr keeps the plain drawing.
void ui_filament_path_canvas_set_selector_rail(lv_obj_t* obj, const char* unit_id,
                                               const helix::ui::tray::RailFaceArt* art,
                                               bool has_carriage);

/**
 * @brief Whether the LINEAR/HUB path continues past the hub to a toolhead
 *
 * False for a unit that feeds no nozzle: the lanes still run into the hub box,
 * but nothing is drawn below it (no trunk, buffer, bypass, toolhead sensor or
 * nozzle), and the toolhead and bypass getters report nothing to anchor on.
 * PARALLEL and MIXED layouts ignore it. Default: true.
 */
void ui_filament_path_canvas_set_feeds_toolhead(lv_obj_t* obj, bool feeds);

/// The value set by ui_filament_path_canvas_set_feeds_toolhead(); true for a null widget.
bool ui_filament_path_canvas_get_feeds_toolhead(lv_obj_t* obj);

/**
 * @brief Set the number of slots
 *
 * @param obj The filament_path_canvas widget
 * @param count Number of slots (1 to helix::kAmsMaxSlots)
 */
void ui_filament_path_canvas_set_slot_count(lv_obj_t* obj, int count);

/**
 * @brief Set the slot overlap amount for lane X position calculation
 *
 * When slots use negative column padding to overlap visually (for 5+ slots),
 * the lane entry points need to match the actual slot center positions.
 *
 * @param obj The filament_path_canvas widget
 * @param overlap Overlap in pixels (same as negative pad_column value)
 */
void ui_filament_path_canvas_set_slot_overlap(lv_obj_t* obj, int32_t overlap);

/**
 * @brief Set the slot width for lane X position calculation
 *
 * Dynamic slot width is calculated by AmsPanel based on available space.
 * This must match the actual slot widget width for lanes to align.
 *
 * @param obj The filament_path_canvas widget
 * @param width Slot width in pixels
 */
void ui_filament_path_canvas_set_slot_width(lv_obj_t* obj, int32_t width);

/**
 * @brief Set the slot grid widget for live position measurement
 *
 * When set, the draw callback measures slot positions directly from the grid's
 * child widgets, ensuring pixel-perfect alignment at any screen size.
 *
 * @param obj The filament_path_canvas widget
 * @param slot_grid The slot_grid lv_obj containing slot child widgets
 */
void ui_filament_path_canvas_set_slot_grid(lv_obj_t* obj, lv_obj_t* slot_grid);

/// The slot grid the canvas lays its lanes out from, or nullptr before one is set.
lv_obj_t* ui_filament_path_canvas_get_slot_grid(lv_obj_t* obj);

/// Lanes that leave a unit's drawing: @p on, whether the drawing shows the lanes' prep sensors
/// (@p draws_prep: no prep band on the tubes then), and which lanes' load sensors report a
/// fault (@p load_fault, @p n lanes). Only faults show. Each lane's marker lies along the unit's
/// bottom edge, as the lanes' entry rises draw it.
void ui_filament_path_canvas_set_art_sensors(lv_obj_t* obj, bool on, bool draws_prep,
                                             const bool* load_fault, int n);

/**
 * @brief Set the active slot (whose path is highlighted)
 *
 * @param obj The filament_path_canvas widget
 * @param slot Slot index (0+), or -1 for none
 */
void ui_filament_path_canvas_set_active_slot(lv_obj_t* obj, int slot);

/**
 * @brief Name a lane an operation works that is not the active one (a lane being ejected)
 *
 * While an operation runs, the flow chevrons also stream along that lane's own filled run,
 * never the trunk or toolhead; the active route keeps its own. Naming a new lane mid-operation
 * restarts the stream. -1: none.
 */
void ui_filament_path_canvas_set_working_slot(lv_obj_t* obj, int slot);

/**
 * @brief Name a lane the unit moves filament along on its own, and which way (a LaneMotion)
 *
 * The flow chevrons stream along that lane's run to the hub inlet, toward the hub or back
 * toward the unit, whatever the toolhead does; the fill still follows the sensors. -1 or
 * LaneMotion::None: none.
 */
void ui_filament_path_canvas_set_lane_motion(lv_obj_t* obj, int slot, int motion);

/**
 * @brief Set the current filament segment position
 *
 * @param obj The filament_path_canvas widget
 * @param segment PathSegment enum value (0-7)
 */
void ui_filament_path_canvas_set_filament_segment(lv_obj_t* obj, int segment);

/**
 * @brief Set the error segment (highlighted in red)
 *
 * @param obj The filament_path_canvas widget
 * @param segment PathSegment enum value (0-7), 0=NONE for no error
 */
void ui_filament_path_canvas_set_error_segment(lv_obj_t* obj, int segment);

/**
 * @brief Set animation progress (for load/unload animations)
 *
 * @param obj The filament_path_canvas widget
 * @param progress Progress 0-100
 */
void ui_filament_path_canvas_set_anim_progress(lv_obj_t* obj, int progress);

/**
 * @brief Set the active filament color
 *
 * @param obj The filament_path_canvas widget
 * @param color RGB color (0xRRGGBB)
 */
void ui_filament_path_canvas_set_filament_color(lv_obj_t* obj, uint32_t color);

/**
 * @brief Force redraw of the path visualization
 *
 * @param obj The filament_path_canvas widget
 */
void ui_filament_path_canvas_refresh(lv_obj_t* obj);

/**
 * @brief Set click callback for slot selection
 *
 * When user taps on a slot's entry point, this callback is invoked.
 *
 * @param obj The filament_path_canvas widget
 * @param cb Callback function (slot_index, user_data)
 * @param user_data User data passed to callback
 */
typedef void (*filament_path_slot_cb_t)(int slot_index, void* user_data);
void ui_filament_path_canvas_set_slot_callback(lv_obj_t* obj, filament_path_slot_cb_t cb,
                                               void* user_data);

/**
 * @brief Start segment transition animation
 *
 * Animates the filament tip moving from one segment to another.
 * Called automatically when filament_segment changes via set_filament_segment().
 *
 * @param obj The filament_path_canvas widget
 * @param from_segment Starting PathSegment (0-7)
 * @param to_segment Target PathSegment (0-7)
 */
void ui_filament_path_canvas_animate_segment(lv_obj_t* obj, int from_segment, int to_segment);

/**
 * @brief Check if animation is currently active
 *
 * @param obj The filament_path_canvas widget
 * @return true if segment or error animation is running
 */
bool ui_filament_path_canvas_is_animating(lv_obj_t* obj);

/**
 * @brief Stop all animations
 *
 * @param obj The filament_path_canvas widget
 */
void ui_filament_path_canvas_stop_animations(lv_obj_t* obj);

/**
 * @brief Set per-slot filament state for multi-filament visualization
 *
 * Shows filament color from spool to the specified sensor position for slots
 * that have filament installed, even when not the active slot.
 *
 * @param obj The filament_path_canvas widget
 * @param slot_index Slot index (0 to helix::kAmsMaxSlots - 1)
 * @param segment PathSegment enum value indicating how far filament extends
 * @param color RGB color (0xRRGGBB) of the filament
 */
void ui_filament_path_canvas_set_slot_filament(lv_obj_t* obj, int slot_index, int segment,
                                               uint32_t color);

/**
 * @brief Set how a slot's filament paints inside its tube when it has several colors
 *
 * A coaxial or gradient spool shows its colors in the tube (filament_ink.h); one color,
 * or a solid mode, paints as ever. The slot's segment and base color come from
 * ui_filament_path_canvas_set_slot_filament().
 *
 * @param colors_csv SlotInfo::multi_color_hexes
 * @param mode SlotInfo::color_mode
 */
void ui_filament_path_canvas_set_slot_ink(lv_obj_t* obj, int slot_index, const char* colors_csv,
                                          const char* mode);

/**
 * @brief Get the per-slot filament path segment currently drawn for a slot
 *
 * Returns the PathSegment enum value (as int) the canvas is rendering for the
 * given slot's lane→hub tube. PathSegment::NONE means no tube is drawn (empty
 * lane). Out-of-range slots and a null/uninitialized widget return
 * PathSegment::NONE.
 *
 * @param obj The filament_path_canvas widget
 * @param slot_index Slot index (0 to helix::kAmsMaxSlots - 1)
 * @return PathSegment enum value (as int) for the slot
 */
int ui_filament_path_canvas_get_slot_filament(lv_obj_t* obj, int slot_index);

/**
 * @brief Set per-slot prep sensor capability flag
 *
 * Controls whether a prep/pre-gate sensor dot is drawn for the given slot.
 * HUB topology (AFC) callers set all slots true; LINEAR topology (Happy Hare)
 * callers set per-slot based on actual pre-gate sensor presence.
 *
 * @param obj The filament_path_canvas widget
 * @param slot Slot index (0 to helix::kAmsMaxSlots - 1)
 * @param has_sensor true if this slot has a prep/pre-gate sensor
 */
void ui_filament_path_canvas_set_slot_prep_sensor(lv_obj_t* obj, int slot, bool has_sensor);

/**
 * @brief Start a lane's tube @p rise px above the lane entry (set_lane_entry)
 *
 * Under a drawn unit whose bottom edge slants, the lane entry is the edge's lowest point and
 * each lane starts where the edge crosses its column.
 */
void ui_filament_path_canvas_set_lane_entry_rise(lv_obj_t* obj, int slot, int32_t rise);

/// Stand a lane's prep band @p drop px below where its tube starts, held a band's width above
/// the lane's row.
void ui_filament_path_canvas_set_lane_band_drop(lv_obj_t* obj, int slot, int32_t drop);

/// The screen rows of @p slot's tube start and prep band, as the canvas lays them out; either
/// out pointer may be null. False off a hub or selector path.
bool ui_filament_path_canvas_get_lane_rows(lv_obj_t* obj, int slot, int32_t* start_out,
                                           int32_t* band_out);

namespace helix::ui {
/// Where a slot's load sensor (AFC's per-lane `load`, read as LANE) stands: none; where the lane
/// leaves its unit; or at the hub's inlet (ILoadSensorPlace::load_sensor_at_hub()), its reading
/// filling the lane's run up to the inlet.
enum class LoadSensorPlace : uint8_t { None, LaneExit, HubInlet };
} // namespace helix::ui

/// Set where a slot's load sensor stands (helix::ui::LoadSensorPlace).
void ui_filament_path_canvas_set_slot_load_sensor(lv_obj_t* obj, int slot,
                                                  helix::ui::LoadSensorPlace place);

/**
 * @brief Set whether a slot reports an error of its own. A lane off the active
 *        route shows it at the point its filament reached.
 */
void ui_filament_path_canvas_set_slot_error(lv_obj_t* obj, int slot, bool has_error);

/**
 * @brief Clear all per-slot filament states
 *
 * Resets all slots to show as idle (no filament installed).
 *
 * @param obj The filament_path_canvas widget
 */
void ui_filament_path_canvas_clear_slot_filaments(lv_obj_t* obj);

/**
 * @brief Show or hide the bypass path entirely
 *
 * When false, the bypass spool, label, path line, and merge sensor are
 * all suppressed.  Used for tool changers where bypass is not a thing.
 * Default: true.
 *
 * @param obj The filament_path_canvas widget
 * @param show true to draw bypass elements, false to hide them
 */
void ui_filament_path_canvas_set_show_bypass(lv_obj_t* obj, bool show);

/**
 * @brief Keep the bypass's room in the path whether or not it is drawn
 *
 * A unit with a bypass lays its path out around it always, so the bypass coming and going
 * (AFC draws it only while engaged) moves nothing else and asks for no other height.
 */
void ui_filament_path_canvas_set_bypass_room(lv_obj_t* obj, bool keep);

/**
 * @brief Set bypass mode active state
 *
 * When bypass is active, shows an alternate filament path from the bypass
 * entry point directly to the toolhead, skipping the MMU slots and hub.
 * Used for external spool feeding.
 *
 * @param obj The filament_path_canvas widget
 * @param active true if bypass mode is active
 */
void ui_filament_path_canvas_set_bypass_active(lv_obj_t* obj, bool active);

/**
 * @brief Set click callback for bypass entry point
 *
 * When user taps on the bypass entry point, this callback is invoked.
 *
 * @param obj The filament_path_canvas widget
 * @param cb Callback function (user_data)
 * @param user_data User data passed to callback
 */
typedef void (*filament_path_bypass_cb_t)(void* user_data);
void ui_filament_path_canvas_set_bypass_callback(lv_obj_t* obj, filament_path_bypass_cb_t cb,
                                                 void* user_data);

/**
 * @brief Set click callback for buffer coil element
 *
 * When user taps on the buffer coil, this callback is invoked.
 *
 * @param obj The filament_path_canvas widget
 * @param cb Callback function (user_data)
 * @param user_data User data passed to callback
 */
typedef void (*filament_path_buffer_cb_t)(void* user_data);
void ui_filament_path_canvas_set_buffer_callback(lv_obj_t* obj, filament_path_buffer_cb_t cb,
                                                 void* user_data);

#if HELIX_HAS_PATH_SENSORS
/**
 * @brief What the path sensors say about one lane, beyond how far its filament reached
 *
 * The lane's band for a disabled sensor is drawn faded; the band of a sensor that contradicts
 * the tracked position is drawn in the warning color with a "!" beside it, which is a tap
 * target (filament_path_canvas_set_sensor_mark_callback()); a homing move's target band
 * pulses in the accent color.
 *
 * @param slot the lane these marks are for; -1 clears them
 */
namespace helix {
struct PathSensorMarks;
} // namespace helix
namespace helix::ui {
void filament_path_canvas_set_sensor_marks(lv_obj_t* obj, int slot,
                                           const helix::PathSensorMarks& marks);
/// Called when the "!" beside a contradicting sensor is tapped.
void filament_path_canvas_set_sensor_mark_callback(lv_obj_t* obj, filament_path_buffer_cb_t cb,
                                                   void* user_data);
} // namespace helix::ui
#endif // HELIX_HAS_PATH_SENSORS

/**
 * @brief Set the units of this unit's hub that sit on other pages of a paging screen
 *
 * On a HUB layout each non-zero side draws a chip beside the hub, "+N units", with a drying
 * glyph before the text when one of them is drying; a tap on it reaches the callback
 * ui_filament_path_canvas_set_offpage_callback() registers.
 *
 * @param before units on earlier pages (the chip left of the hub); 0 for none
 * @param before_drying one of those is drying
 * @param after units on later pages (the chip right of the hub); 0 for none
 * @param after_drying one of those is drying
 */
void ui_filament_path_canvas_set_offpage_units(lv_obj_t* obj, int before, bool before_drying,
                                               int after, bool after_drying);

namespace helix::ui {
struct PathViewScale;
}
/**
 * @brief Size the hub, buffer, tube, sensors and head from one view scale
 *
 * The head keeps the scale's size at every canvas height (it never shrinks to make room), and
 * a scale with buffer_in_hub draws the buffer's state inside the hub box. A scale with unit 0
 * returns the widget to its theme sizes.
 */
void ui_filament_path_canvas_set_view_scale(lv_obj_t* obj, const helix::ui::PathViewScale& scale);

/**
 * @brief Keep @p px columns clear at both ends of the widget, over a band of rows
 *
 * Controls overlaid on the widget's edges (the paging arrows) sit there; the off-page
 * chips stop short of them wherever they would share rows with a control. @p y_top and @p y_bottom
 * are the rows the controls span, in absolute display coordinates; with @p y_bottom <= @p y_top the
 * reserve holds on every row. 0 px clears nothing.
 */
void ui_filament_path_canvas_set_edge_reserve(lv_obj_t* obj, int32_t px, int32_t y_top = 0,
                                              int32_t y_bottom = 0);

/**
 * @brief Where the hub (or selector) box is, in absolute display coordinates
 *
 * Computed from the same frame the renderer draws, so it is right before the first paint.
 * False for a layout with no such box (MIXED, PARALLEL) or before the widget has a size.
 */
bool ui_filament_path_canvas_get_hub_box(lv_obj_t* obj, lv_area_t* area_out);

/**
 * @brief Where the toolhead glyph is drawn, in absolute display coordinates
 *
 * The same frame and glyph bounds the renderer draws (LINEAR and HUB layouts).
 * False for other layouts, for a path that feeds no toolhead, or before the
 * widget has a size.
 */
bool ui_filament_path_canvas_get_toolhead_box(lv_obj_t* obj, lv_area_t* area_out);

/// The height the canvas needs to lay its path out at full size, its top where it is
/// (linear_hub_required_height()): its own height when that fits. 0 for a topology without a
/// hub-and-toolhead path.
int32_t ui_filament_path_canvas_required_height(lv_obj_t* obj);

/**
 * @brief Set the unit's hub (or selector) output sensor
 *
 * With the sensor the hub's output edge carries a clamp band, and filament the sensor
 * reads with no lane to own it fills the trunk as far as the hub's output.
 *
 * @param obj The filament_path_canvas widget
 * @param has_sensor Whether the unit reports a hub/output sensor
 * @param triggered Whether that sensor reads filament
 */
void ui_filament_path_canvas_set_hub_sensor(lv_obj_t* obj, bool has_sensor, bool triggered);

/**
 * @brief Set how much of the bowden (output) tube a load or unload has filled,
 *        in percent from the hub end, or -1 when the backend reports none
 *
 * While the active lane's filament is in the bowden, only that share of the
 * tube is drawn filled.
 */
void ui_filament_path_canvas_set_bowden_fill(lv_obj_t* obj, int percent);

/// How long the backend expects a bowden move to take, in ms (-1: unknown): paces the
/// simulated tip of a load or unload across the bowden.
void ui_filament_path_canvas_set_bowden_move_ms(lv_obj_t* obj, int ms);

/**
 * @brief Set where the spool box's front edge sits, in pixels below the slot
 *        grid's top (INT32_MIN for no box): the lanes enter the path there and
 *        their prep sensor bands clamp that edge
 */
void ui_filament_path_canvas_set_lane_entry(lv_obj_t* obj, int32_t offset_from_slot_grid);

/**
 * @brief Set nozzle heat active state
 *
 * When heat is active, draws a pulsing orange/red glow around the nozzle tip
 * to indicate the nozzle is heating. Uses an 800ms pulse cycle.
 *
 * @param obj The filament_path_canvas widget
 * @param active true when nozzle is heating, false otherwise
 */
void ui_filament_path_canvas_set_heat_active(lv_obj_t* obj, bool active);

/**
 * @brief Show the manual Extrude / Retract that is running
 *
 * @p motion is a helix::FilamentMotion value (0 idle, 1 extrude, 2 retract).
 * While it is not idle the flow chevrons stream along the active path, toward
 * the nozzle on an extrude and back toward the spool on a retract; with
 * animations off they stand still. XML binds it with
 * bind_motion="filament_manual_motion".
 */
void ui_filament_path_canvas_set_manual_motion(lv_obj_t* obj, int motion);

/// The manual motion last set (helix::FilamentMotion value).
int ui_filament_path_canvas_get_manual_motion(lv_obj_t* obj);

/// Whether the flow chevrons currently travel back toward the spool.
bool ui_filament_path_canvas_flow_reversed(lv_obj_t* obj);

/**
 * @brief Name the filament operation the system is running
 *
 * @p action is a helix::AmsAction value. LOADING and UNLOADING start the flow
 * chevrons, toward the nozzle and back toward the spool, for as long as the
 * operation runs, along the filled part of the active path only; any other
 * action ends the stream once the running segment slide finishes.
 */
void ui_filament_path_canvas_set_action(lv_obj_t* obj, int action);

/**
 * @brief Set buffer fault state for hub tinting
 *
 * Tints the hub box based on buffer health:
 *   0 = no fault (normal filament color tint)
 *   1 = approaching fault (yellow tint)
 *   2 = fault detected (red tint)
 *
 * @param obj The filament_path_canvas widget
 * @param state Buffer fault state (-1=untinted, 0=healthy, 1=warning, 2=fault)
 */
void ui_filament_path_canvas_set_buffer_fault_state(lv_obj_t* obj, int state);

/**
 * @brief Set buffer element info (presence and state)
 *
 * Shows a small buffer/spring icon on the path between hub output and toolhead.
 * Used for AFC TurtleNeck buffers and Happy Hare sync feedback (eSpooler).
 *
 * @param obj The filament_path_canvas widget
 * @param present true to draw the buffer element
 * @param state 0=neutral (even coil), 1=compressed (tight coil), 2=tension (stretched coil)
 * @param label Text drawn in the box: "BUF", or "FPS" for a filament pressure
 *              sensor. A static string; the canvas keeps the pointer.
 */
void ui_filament_path_canvas_set_buffer_info(lv_obj_t* obj, bool present, int state,
                                             const char* label = "BUF");

/**
 * @brief Set proportional buffer bias for smooth color interpolation
 *
 * When set to a valid value (> -1.5), the buffer box border takes the buffer
 * bands' token for its fault state: text_muted on target, warning, danger.
 * When unavailable (-2.0), falls back to discrete 3-state color logic.
 *
 * @param obj The filament_path_canvas widget
 * @param bias Bias value [-1.0,1.0], or -2.0 for unavailable (discrete mode)
 */
void ui_filament_path_canvas_set_buffer_bias(lv_obj_t* obj, float bias);

/**
 * @brief Set bypass entry filament color
 * @param obj The filament_path_canvas widget
 * @param color RGB color (0xRRGGBB) for bypass filament
 */
void ui_filament_path_canvas_set_bypass_color(lv_obj_t* obj, uint32_t color);

/**
 * @brief Set whether an external spool is assigned to bypass
 * @param obj The filament_path_canvas widget
 * @param has_spool true if spool assigned (shows filled box), false (shows empty indicator)
 */
void ui_filament_path_canvas_set_bypass_has_spool(lv_obj_t* obj, bool has_spool);

/**
 * @brief Compute where the bypass tube terminates (absolute screen coords).
 *
 * The owning panel anchors its shared BypassSpoolWidgets overlay at this
 * point. Returns false when bypass isn't enabled (`show_bypass=false`), when a LINEAR/HUB
 * path feeds no toolhead, or the canvas hasn't been laid out yet.
 */
bool ui_filament_path_canvas_get_bypass_merge_pos(lv_obj_t* obj, int32_t* cx_out, int32_t* cy_out);

namespace helix::ui {
/**
 * @brief Place the bypass spool beside a drawn unit
 *
 * The spool's tube drops to the merge line under its centre, and the hub bar keeps clear of it.
 *
 * @param obj The filament_path_canvas widget
 * @param cx The spool's centre, px from the canvas's left edge; -1 restores the default spot
 * @param spool_size The spool's edge in px; 0 restores the lane spool size
 * @param side_entry The spool stands across the merge line, and the tube runs into its card's
 *        left side instead of dropping from under it
 * @param rim_x With @p side_entry, where the spool's drawn rim crosses the tube's rows, px from
 *        the canvas's left edge: the tube runs up to it, stopping short; -1 to the card's side
 */
void filament_path_set_bypass_spot(lv_obj_t* obj, int32_t cx, int32_t spool_size,
                                   bool side_entry = false, int32_t rim_x = -1);

/// The width the path draws a tube at, its halo included: the rows a tube end covers.
int32_t filament_path_tube_width(lv_obj_t* obj);

/// The hub or selector box as drawn whole, clipped by no bypass spool beside it: what a spool
/// standing below the unit must clear, whatever spot the spool held before. Absolute coords.
bool filament_path_get_hub_box_unclipped(lv_obj_t* obj, lv_area_t* area_out);

/// Where the bypass tube would terminate at its default spot, before any
/// filament_path_set_bypass_spot(): the spot a unit view starts from. A bypass the path keeps the
/// room of (ui_filament_path_canvas_set_bypass_room()) has its home drawn or not.
bool filament_path_get_bypass_home(lv_obj_t* obj, int32_t* cx_out, int32_t* cy_out);
} // namespace helix::ui

/**
 * @brief Set the mapped tool index for a slot
 *
 * Overrides the default slot-index-as-tool-number with the actual AFC map value.
 * Used to show correct T-labels (e.g., T0,T2,T1,T3) in parallel/mixed topologies.
 *
 * @param obj The filament_path_canvas widget
 * @param slot Slot index (0 to helix::kAmsMaxSlots - 1)
 * @param tool Mapped tool number, or -1 to fall back to slot index
 */
void ui_filament_path_canvas_set_slot_mapped_tool(lv_obj_t* obj, int slot, int tool);

/**
 * @brief Set the caption naming the lane whose spool feeds this one
 *
 * A lane fed from storage upstream of it ("ACE 2 · 3") draws that caption on
 * its column, so the path names where its filament comes from. NULL or an
 * empty string clears it; the text is copied. PARALLEL topology draws it.
 *
 * @param obj The filament_path_canvas widget
 * @param slot Slot index (0 to helix::kAmsMaxSlots - 1)
 * @param caption Caption text, or NULL for none
 */
void ui_filament_path_canvas_set_slot_upstream(lv_obj_t* obj, int slot, const char* caption);

/**
 * @brief Read back a slot's upstream caption ("" when it has none)
 *
 * @param obj The filament_path_canvas widget
 * @param slot Slot index (0 to helix::kAmsMaxSlots - 1)
 * @param out Buffer receiving the caption
 * @param out_size Size of @p out
 */
void ui_filament_path_canvas_get_slot_upstream(lv_obj_t* obj, int slot, char* out, size_t out_size);

/**
 * @brief Set the badge on the toolhead each lane feeds
 *
 * @p badges[i] is lane i's, as active_slot_head_badge_label() spells it; a
 * lane at or past @p count, or with an empty string, is badged with its mapped
 * tool's G-code name.
 */
void ui_filament_path_canvas_set_head_badges(lv_obj_t* obj, const char* const* badges, int count);

/// The Klipper extruder of the toolhead each lane feeds (active_slot_head_extruder()), lane
/// by lane, for the colors that head is drawn in; a lane past the end, or named "", draws the
/// active tool's head.
void ui_filament_path_canvas_set_head_extruders(lv_obj_t* obj,
                                                const std::vector<std::string>& extruders);

/// The extruder handed in for @p slot's head, copied into @p out (empty when none).
void ui_filament_path_canvas_get_head_extruder(lv_obj_t* obj, int slot, char* out, size_t out_size);

/// The badge set for lane @p slot (empty when none), copied into @p out.
void ui_filament_path_canvas_get_head_badge(lv_obj_t* obj, int slot, char* out, size_t out_size);

/**
 * @brief Set whether a slot's lane routes through the hub (MIXED topology)
 *
 * In MIXED topology (e.g., Box Turtle + OpenAMS), some lanes go through the
 * shared hub while others connect directly to an extruder. This flag drives
 * the draw_mixed_topology() rendering decision per lane.
 *
 * @param obj The filament_path_canvas widget
 * @param slot Slot index (0 to helix::kAmsMaxSlots - 1)
 * @param is_hub true if lane routes through hub, false for direct-to-extruder
 */
void ui_filament_path_canvas_set_slot_hub_routed(lv_obj_t* obj, int slot, bool is_hub);

/**
 * Set eject mode on the filament path canvas.
 *
 * When eject mode is false (default) and the active slot has a prep sensor,
 * the filament segment is clamped to a minimum of LANE so that retract
 * animations stop at the lane sensor instead of overshooting past the
 * slot/prep sensor. Set to true when an eject operation is in progress
 * so the animation can show filament fully leaving the lane.
 *
 * @param obj The filament_path_canvas widget
 * @param eject true to allow segment below LANE, false to clamp
 */
void ui_filament_path_canvas_set_eject_mode(lv_obj_t* obj, bool eject);

/**
 * @brief Set whether the unit reports a toolhead filament sensor
 *
 * LINEAR/HUB draws the toolhead sensor band on the trunk only when it does,
 * whether or not the bypass is shown. Defaults to true.
 *
 * @param obj The filament_path_canvas widget
 * @param has_sensor true when the unit has a toolhead sensor
 * @param triggered true when that sensor reads filament. With no lane on the
 *        trunk and the system's error at the toolhead, the band and the run
 *        into the nozzle show the fault, and a tap on the head reaches the
 *        toolhead callback with slot -1.
 */
void ui_filament_path_canvas_set_toolhead_sensor(lv_obj_t* obj, bool has_sensor,
                                                 bool triggered = false);

/**
 * @brief Set click callback for the selector/hub box
 *
 * When the user taps the selector/hub box on the path diagram, this callback
 * is invoked with the click point. Used to open the Happy Hare selector
 * context menu. Fires for LINEAR (selector) and HUB topologies only.
 *
 * @param obj The filament_path_canvas widget
 * @param cb Callback function (click_pt, user_data)
 * @param user_data User data passed to callback
 */
typedef void (*hub_callback_t)(lv_point_t click_pt, void* user_data);
void ui_filament_path_canvas_set_hub_callback(lv_obj_t* obj, hub_callback_t cb, void* user_data);

/// A tap on an off-page chip beside the hub: @p side 0 for the units on earlier pages, 1 for
/// later ones.
typedef void (*offpage_callback_t)(int side, void* user_data);
void ui_filament_path_canvas_set_offpage_callback(lv_obj_t* obj, offpage_callback_t cb,
                                                  void* user_data);

/// Whether a tap on the hub has actions to offer (a selector's menu): only then does the hub
/// carry its gear. True until set.
void ui_filament_path_canvas_set_hub_actions(lv_obj_t* obj, bool has_actions);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
namespace helix::ui {
/// The state last given to ui_filament_path_canvas_set_buffer_fault_state()
/// (-1 untinted, 0 healthy, 1 warning, 2 fault); 0 for a non-canvas object.
int filament_path_canvas_buffer_fault_state(lv_obj_t* obj);

/// Free the canvas buffer of a path that is no longer on screen. The next time
/// the widget is drawn, the buffer is allocated once and the path repainted.
void filament_path_canvas_release_buffer(lv_obj_t* obj);

/**
 * @brief Set click callback for a toolhead on a PARALLEL (one head per tool) path
 *
 * A tap on a head reaches this callback; a tap on its filament tube or spool
 * still reaches the slot callback. With none set, a head tap reaches the slot
 * callback too.
 *
 * @param obj The filament_path_canvas widget
 * @param cb Callback function (slot_index, user_data)
 * @param user_data User data passed to callback
 */
void filament_path_canvas_set_toolhead_callback(lv_obj_t* obj, filament_path_slot_cb_t cb,
                                                void* user_data);

/**
 * @brief Pure coordinate hit-test for an axis-aligned box.
 *
 * Returns true when point @p p falls within the box centered at (@p cx, @p cy)
 * with width @p w and height @p h, expanded by @p margin on each side.
 *
 * NOTE: argument order is width-then-height.
 */
bool hub_box_hit(lv_point_t p, int32_t cx, int32_t cy, int32_t w, int32_t h, int32_t margin);

/**
 * @brief Hit-test against a box the renderer recorded in absolute coordinates.
 *
 * The widget can move after the render that recorded @p box (an overlay sliding
 * in, a scrolled parent) and its drawn pixels move with it, so @p p is shifted
 * by how far the widget's origin has travelled from @p rendered_origin to
 * @p current_origin before the test.
 */
bool recorded_box_hit(lv_point_t p, const lv_area_t& box, lv_point_t rendered_origin,
                      lv_point_t current_origin, int32_t margin, int32_t min_size = 0);

/// The least width and height a small widget drawn on a path (a hub, the buffer's meter, a
/// "+N units" chip) takes as a tap target, however small it draws: a finger's width. The unit
/// view's and the overview's paths both use it.
inline constexpr int32_t kPathFingerPx = 44;
/// How far past the drawn head a tap still reaches a faulted head: short of the hub box above.
inline constexpr int32_t kToolheadTapMarginPx = 8;

/// What a tap on a PARALLEL path landed on.
enum class ParallelTapTarget : uint8_t {
    None,
    Toolhead, ///< A tool's head glyph
    Lane,     ///< A tool's filament tube or spool, above its entry sensor
};

struct ParallelTap {
    ParallelTapTarget target = ParallelTapTarget::None;
    int slot = -1;
};

/// Where a PARALLEL path draws its lanes and heads, for parallel_tap_at().
struct ParallelTapLayout {
    const int32_t* slot_x = nullptr; ///< Each column's center x
    int slot_count = 0;
    int32_t sensor_y = 0;        ///< A lane owns at least everything above this row
    int32_t lane_half_width = 0; ///< A lane's reach either side of its column
    lv_area_t head{};            ///< A head glyph's drawn bounds, x relative to its column
    /// Each head's center x where the heads stand apart from their lanes; null: under them.
    const int32_t* head_x = nullptr;
};

/**
 * @brief Pure hit-test for a tap on a PARALLEL path.
 *
 * Above the head glyph's top a tap is a lane's, and above the sensor row it
 * is a lane's however tall the glyph is drawn, so a tap on a tube never
 * reaches a head. Below that a tap is a head's only inside a drawn glyph
 * (bounds inclusive). Where neighbours overlap, the nearest column answers.
 */
ParallelTap parallel_tap_at(lv_point_t p, const ParallelTapLayout& layout);
} // namespace helix::ui
#endif
