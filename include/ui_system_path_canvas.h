// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl/lvgl.h"

/**
 * @file ui_system_path_canvas.h
 * @brief System path visualization widget for multi-unit AMS overview panel
 *
 * Draws a schematic "system path" from each unit to the toolhead(s) it feeds.
 * Each unit card stands for the merge of its own lanes, so one line leaves
 * it. A hub box is drawn only where two or more lines enter one nozzle: one
 * box at that junction, one line out to the nozzle (nozzle_feed()).
 *
 * Visual layout (vertical, top to bottom):
 *   - Entry points at top (one per unit, under its unit card)
 *   - Lines from each unit toward the nozzle it feeds
 *   - A hub box ("HUB", with the buffer's mini meter when the hub carries the
 *     buffer) where two or more lines meet
 *   - The output line down to the nozzle, with a box holding the buffer's meter
 *     on a lone line that has one
 *   - Simplified nozzle icon at bottom
 *
 * The tubes and sensor bands are planned into the same route plan as the
 * detail views and painted by the same painter (ui_system_path_plan.h).
 *
 * XML usage:
 * @code{.xml}
 * <system_path_canvas name="sys_path"
 *                     width="100%" height="150"/>
 * @endcode
 */

/**
 * @brief Register the system_path_canvas widget with LVGL's XML system
 *
 * Must be called BEFORE any XML files using <system_path_canvas> are registered.
 */
void ui_system_path_canvas_register(void);

/**
 * @brief Create a system path canvas widget programmatically
 *
 * @param parent Parent LVGL object
 * @return Created widget or NULL on failure
 */
lv_obj_t* ui_system_path_canvas_create(lv_obj_t* parent);

/**
 * @brief Set the number of units
 *
 * @param obj The system_path_canvas widget
 * @param count Number of units (1-8)
 */
void ui_system_path_canvas_set_unit_count(lv_obj_t* obj, int count);

/**
 * @brief Set the X center of a unit's entry stem
 *
 * @param obj The system_path_canvas widget
 * @param unit_index Unit index (0-7)
 * @param center_x Unit card center, in pixels relative to this canvas's left edge
 *
 * The caller MUST re-push this whenever the unit-card row scrolls: that row is an
 * independently scrollable container, so an anchor sampled once goes stale and
 * leaves every stem pointing at where its card used to be. The canvas clamps the
 * value into its own bounds, so a card scrolled out of view parks its stem at the
 * edge instead of being drawn off-canvas.
 */
void ui_system_path_canvas_set_unit_x(lv_obj_t* obj, int unit_index, int32_t center_x);

/**
 * @brief Set the active unit (whose path is highlighted)
 *
 * @param obj The system_path_canvas widget
 * @param unit_index Unit index (0+), or -1 for none
 */
void ui_system_path_canvas_set_active_unit(lv_obj_t* obj, int unit_index);

/**
 * @brief Set the active filament color
 *
 * @param obj The system_path_canvas widget
 * @param color RGB color (0xRRGGBB)
 */
void ui_system_path_canvas_set_active_color(lv_obj_t* obj, uint32_t color);

/**
 * @brief Set whether filament is loaded through to the nozzle
 *
 * When true, the active unit's path is colored all the way through
 * the combiner hub to the nozzle.
 *
 * @param obj The system_path_canvas widget
 * @param loaded true if filament reaches nozzle
 */
void ui_system_path_canvas_set_filament_loaded(lv_obj_t* obj, bool loaded);

/**
 * @brief Set the status text drawn to the left of the nozzle
 *
 * @param obj The system_path_canvas widget
 * @param text Status text (e.g., "Idle", "Loading T0"), or NULL to clear
 */
void ui_system_path_canvas_set_status_text(lv_obj_t* obj, const char* text);

/**
 * @brief Set bypass path state
 *
 * Configures the bypass filament path (direct feed to toolhead, bypassing AMS units).
 * Bypass is drawn inside the canvas to the right of the hub area (no external card).
 *
 * @param obj The system_path_canvas widget
 * @param has_bypass Whether to show the bypass path at all
 * @param bypass_active Whether bypass is the active path (current_slot == -2)
 * @param bypass_color RGB color when bypass is active (0xRRGGBB)
 */
void ui_system_path_canvas_set_bypass(lv_obj_t* obj, bool has_bypass, bool bypass_active,
                                      uint32_t bypass_color);

/// Set whether an external spool is assigned to bypass
void ui_system_path_canvas_set_bypass_has_spool(lv_obj_t* obj, bool has_spool);

/// Compute where the bypass tube terminates at the merge point (absolute
/// screen coords). The panel anchors its shared BypassSpoolWidgets overlay
/// such that the spool sits a short visible tube segment above this point.
/// Returns false when bypass isn't supported or the canvas hasn't been laid
/// out yet.
bool ui_system_path_canvas_get_bypass_merge_pos(lv_obj_t* obj, int32_t* cx_out, int32_t* cy_out);

/**
 * @brief Set per-unit hub sensor state
 *
 * Each unit can have its own hub sensor, drawn on that unit's line near
 * the merge area.
 *
 * @param obj The system_path_canvas widget
 * @param unit_index Unit index (0-7)
 * @param has_sensor Whether this unit has a hub sensor
 * @param triggered Whether filament is detected at this unit's hub sensor
 */
void ui_system_path_canvas_set_unit_hub_sensor(lv_obj_t* obj, int unit_index, bool has_sensor,
                                               bool triggered);

/**
 * @brief Set whether the system has a toolhead sensor
 *
 * The toolhead sensor's band sits on the output line between hub and nozzle;
 * its state follows the filament segment.
 *
 * @param obj The system_path_canvas widget
 * @param has_toolhead_sensor Whether the system has a toolhead entry sensor
 */
/// @p triggered: the sensor reads filament. With nothing on the trunk and the error at the
/// toolhead, the run into the head fills in the error color (a strand no lane owns).
void ui_system_path_canvas_set_toolhead_sensor(lv_obj_t* obj, bool has_toolhead_sensor,
                                               bool triggered = false);

/**
 * @brief Set how far the active filament has reached (a PathSegment value)
 */
void ui_system_path_canvas_set_filament_segment(lv_obj_t* obj, int segment);

/**
 * @brief Set where the system reports a filament error (a PathSegment value, 0 = none)
 *
 * The error marks the active route's span and sensor band at that segment.
 */
void ui_system_path_canvas_set_error_segment(lv_obj_t* obj, int segment);

/**
 * @brief Set a unit's furthest-loaded lane: how far it reached (a PathSegment
 *        value) and its filament color (0xRRGGBB)
 *
 * An inactive unit whose hub sensor reads filament draws its route and hub
 * band in this color.
 */
void ui_system_path_canvas_set_unit_lane(lv_obj_t* obj, int unit_index, int segment,
                                         uint32_t color);

/**
 * @brief Set the lane a physical tool holds: how far it reached at that tool (a PathSegment
 *        value) and its filament color (0xRRGGBB)
 *
 * A tool other than the active one draws its line in this color once that reading reaches
 * its toolhead, so a parked, loaded tool still shows its filament.
 */
namespace helix::ui {
void ui_system_path_canvas_set_tool_lane(lv_obj_t* obj, int tool_index, int segment,
                                         uint32_t color);
} // namespace helix::ui

/**
 * @brief Set the buffer on the output line (single-toolhead layout)
 *
 * Drawn as the meter the unit view's hub carries, from ams_detail_buffer_box(info, -1).
 * With two or more units it sits in the combiner's box; with one, in a box of its own on
 * the output line.
 *
 * @param obj The system_path_canvas widget
 * @param present Whether the system reading has a buffer
 * @param fault Severity: -1 untinted, 0 neutral, 1 warning, 2 danger
 * @param position Where it sits on its travel, buffer_meter_position()
 */
namespace helix::ui {
void ui_system_path_canvas_set_buffer(lv_obj_t* obj, bool present, int fault, float position);

/**
 * @brief Set a unit's hub and the buffer under it (several-toolhead layout)
 *
 * Units given the same non-zero @p hub_group are on one physical hub; 0 is a
 * unit on a hub of its own. Every line into one nozzle meets in one box, so a
 * shared hub is drawn as that box. The buffer is drawn in the junction's hub
 * box when the lowest unit there with a buffer has one, or as a box on the
 * line of a unit that feeds its nozzle alone.
 *
 * @param present Whether the hub has a buffer
 * @param fault Severity as in ui_system_path_canvas_set_buffer()
 * @param position As in ui_system_path_canvas_set_buffer()
 */
void ui_system_path_canvas_set_unit_hub(lv_obj_t* obj, int unit_index, int hub_group, bool present,
                                        int fault, float position);
} // namespace helix::ui

/**
 * @brief Set per-unit tool routing info
 *
 * For mixed topology systems, each unit can route to different tools:
 * - PARALLEL units (Box Turtle): 4 lanes fan out to T0-T3 (4 separate tools)
 * - HUB units (OpenAMS): all lanes converge to 1 tool (e.g., T4)
 *
 * @param obj The system_path_canvas widget
 * @param unit_index Unit index (0-7)
 * @param tool_count Number of tools this unit feeds (BT=4, OpenAMS=1)
 * @param first_tool First tool index for this unit (e.g., 0 for BT, 4 for OpenAMS)
 */
void ui_system_path_canvas_set_unit_tools(lv_obj_t* obj, int unit_index, int tool_count,
                                          int first_tool);

/**
 * @brief Mark a unit column as a box that is not on the bus
 *
 * An absent unit keeps its column (the card above it stays in place) but
 * draws no stem, hub or route.
 */
namespace helix::ui {
void ui_system_path_canvas_set_unit_absent(lv_obj_t* obj, int unit_index, bool absent);
} // namespace helix::ui

/**
 * @brief Set per-unit topology
 *
 * @param obj The system_path_canvas widget
 * @param unit_index Unit index (0-7)
 * @param topology 0=LINEAR, 1=HUB, 2=PARALLEL
 */
void ui_system_path_canvas_set_unit_topology(lv_obj_t* obj, int unit_index, int topology);

/**
 * @brief Set total tool count across all units
 *
 * @param obj The system_path_canvas widget
 * @param total_tools Total number of tools (e.g., 6 for BT(4) + OpenAMS(1) + OpenAMS(1))
 */
void ui_system_path_canvas_set_total_tools(lv_obj_t* obj, int total_tools);

/**
 * @brief Set the currently active tool
 *
 * @param obj The system_path_canvas widget
 * @param tool_index Active tool index (0+), or -1 for none
 */
void ui_system_path_canvas_set_active_tool(lv_obj_t* obj, int tool_index);

/**
 * @brief Set the virtual tool number (slot-based) for single-nozzle label
 *
 * When multiple slots feed a single toolhead, this shows the virtual tool
 * number (e.g. "T3" when slot 3 is loaded) next to the nozzle.
 *
 * @param obj The system_path_canvas widget
 * @param tool_index Virtual tool index, or -1 for none
 */
void ui_system_path_canvas_set_current_tool(lv_obj_t* obj, int tool_index);

/**
 * @brief Set virtual tool numbers for badge labels
 *
 * Maps physical nozzle positions to AFC virtual tool numbers for display.
 * When set, tool badges show the virtual number (e.g., "T4") instead of
 * the physical position index (e.g., "T1").
 *
 * @param obj The system_path_canvas widget
 * @param numbers Array of virtual tool numbers (one per physical tool)
 * @param count Number of entries in the array
 */
void ui_system_path_canvas_set_tool_virtual_numbers(lv_obj_t* obj, const int* numbers, int count);

/**
 * @brief Set the letter prefixed to every toolhead badge number
 *
 * 'T' (the default) means the numbers are AFC per-lane `map` aliases; 'E' means
 * they are Klipper extruder identities. The two disagree on tool changers
 * (#1229), so the letter is what tells the user which one is on screen.
 *
 * @param obj The system_path_canvas widget
 * @param prefix Badge letter; ignored when '\0'
 */
void ui_system_path_canvas_set_tool_label_prefix(lv_obj_t* obj, char prefix);

/**
 * @brief Who pages the card row when a "+N units" chip is tapped
 *
 * The chip stands over the tubes of the units scrolled off one edge of the card
 * row; @p cb gets side 0 for the left edge, 1 for the right.
 */
namespace helix::ui {
void ui_system_path_canvas_set_parked_chip_callback(lv_obj_t* obj,
                                                    void (*cb)(int side, void* user_data),
                                                    void* user_data);
} // namespace helix::ui

/**
 * @brief Force redraw of the path visualization
 *
 * @param obj The system_path_canvas widget
 */
void ui_system_path_canvas_refresh(lv_obj_t* obj);

#ifdef __cplusplus
}
#endif
