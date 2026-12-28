// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"

#ifdef __cplusplus
extern "C" {
#endif

#include "lvgl/lvgl.h"

/**
 * @file ui_ams_slot.h
 * @brief Custom LVGL XML widget for AMS filament slot display
 *
 * The ams_slot widget encapsulates a single AMS slot with:
 * - Color swatch showing filament color (bound to ams_slot_N_color subject)
 * - Status icon (available, loaded, blocked, etc.)
 * - Material label (PLA, PETG, etc.)
 * - Slot number badge
 * - Active slot highlight border
 *
 * XML usage:
 * @code{.xml}
 * <ams_slot slot_index="0"/>
 * <ams_slot slot_index="1"/>
 * @endcode
 *
 * The widget automatically creates observers on AmsState subjects based on
 * slot_index and cleans them up when the widget is deleted.
 */

/**
 * @brief Register the ams_slot widget with LVGL's XML system
 *
 * Must be called AFTER AmsState::init_subjects() and BEFORE any XML files
 * using <ams_slot> are registered.
 */
void ui_ams_slot_register(void);

/**
 * @brief Get the slot index from an ams_slot widget
 *
 * @param obj The ams_slot widget
 * @return Slot index (0-15), or -1 if not an ams_slot widget
 */
int ui_ams_slot_get_index(lv_obj_t* obj);

/**
 * @brief Set the slot index on an ams_slot widget
 *
 * This re-creates the observers for the new slot index.
 * Generally only called during initial XML parsing.
 *
 * @param obj The ams_slot widget
 * @param slot_index Slot index (0-15)
 */
void ui_ams_slot_set_index(lv_obj_t* obj, int slot_index);

/**
 * @brief Force refresh of all visual elements from current AmsState
 *
 * Useful after backend sync or when slot becomes visible.
 *
 * @param obj The ams_slot widget
 */
void ui_ams_slot_refresh(lv_obj_t* obj);

/**
 * @brief Get the current fill level of a slot
 *
 * @param obj The ams_slot widget
 * @return Fill level (0.0-1.0), or 1.0 if not an ams_slot widget
 */
float ui_ams_slot_get_fill_level(lv_obj_t* obj);

/**
 * @brief Set layout info for staggered label positioning
 *
 * When there are many slots (>4), labels are staggered vertically to avoid
 * overlap. This function tells the slot its position in the sequence so it
 * can position its label at Low/Medium/High height.
 *
 * @param obj         The ams_slot widget
 * @param slot_index  This slot's index (0-based)
 * @param total_count Total number of slots being displayed
 * @param label_rows  Rows the row's labels stand in above the unit, alternating
 *                    lane by lane; 0 decides from @p total_count and keeps up to
 *                    four labels in their slots
 * @param spool_rows  Rows the spools stand in (AmsSlotLayout::spool_rows). With two, every
 *                    label stands in its own slot over its spool: a spool row holds only
 *                    every other lane, so its labels have the room
 */
void ui_ams_slot_set_layout_info(lv_obj_t* obj, int slot_index, int total_count, int label_rows = 0,
                                 int spool_rows = 1);

namespace helix::ui {
struct AmsSlotHitBand;

/// Narrow the slot's tap area to the band it owns in an overlapping row (ui_ams_slot_layout.h).
void ams_slot_set_hit_band(lv_obj_t* obj, const AmsSlotHitBand& band);

/// The width @p text takes on the slot's remaining line (what is left on its spool).
int32_t ams_slot_remaining_width(lv_obj_t* obj, const char* text);

/// Shows the slot's remaining line under its material, or takes it and its height away. The
/// row's layout decides, for every slot alike, so the spools of a row stay level; a new number
/// on a shown line moves nothing.
void ams_slot_show_remaining(lv_obj_t* obj, bool show);

/// Whether a lane's tool badge tells the user anything on this rig: false when
/// the backend draws the tool elsewhere (a tool changer's toolhead labels) or
/// every tool feeds the lane of its own number (tool_badges_add_information()).
bool slot_tool_badges_informative();
} // namespace helix::ui

/**
 * @brief Move label and leader line to an external container for z-ordering
 *
 * When slots overlap visually, labels can be obscured by adjacent slots.
 * This function reparents the label and leader line to an overlay container
 * that renders on top of all slots.
 *
 * @param obj           The ams_slot widget
 * @param labels_layer  Target container for label/leader (should be above slots in z-order)
 * @param slot_center_x X position of slot center in labels_layer coords
 * @param max_width     Label width in px, centered on the slot; 0 keeps its own
 */
void ui_ams_slot_move_label_to_layer(lv_obj_t* obj, lv_obj_t* labels_layer, int32_t slot_center_x,
                                     int32_t max_width);

/**
 * @brief Move status badge to an external container for z-ordering
 *
 * Reparents the status badge (slot number indicator) to a badge layer
 * that renders in front of the tray.
 *
 * @param obj           The ams_slot widget
 * @param badge_layer   Target container (should be above tray in z-order)
 * @param slot_center_x X position of slot center in badge_layer coords
 */
/**
 * @brief Detach reparented widgets (badges, labels) from slot data
 *
 * Nulls out pointers to widgets that were reparented to external layers
 * (badge_layer, labels_layer). Must be called before those layers are
 * cleaned, to prevent dangling pointer access in deferred observer callbacks.
 *
 * @param obj The ams_slot widget
 */
void ui_ams_slot_detach_layers(lv_obj_t* obj);

/**
 * @brief Show the lane's own humidity (droplet + value) above its material label
 *
 * Used under a per-lane lid; the value follows ui_ams_slot_refresh().
 */
// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_lane_humidity_visible(lv_obj_t* obj, bool visible);

/// The slot's lane-humidity row (droplet icon, then the value), or nullptr.
// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_lane_humidity(lv_obj_t* obj);

/// The slot's lane-number badge, wherever it is parented, or nullptr.
// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_status_badge(lv_obj_t* obj);

/// The slot's tool tag ("T0"), wherever it stands: in the slot, or on the labels layer beside
/// its label (ui_ams_slot_move_tool_badge_to_layer()).
lv_obj_t* ui_ams_slot_get_tool_badge(lv_obj_t* obj);

/// Move the slot's tool tag onto @p labels_layer, which clips nothing a label stands on, so it
/// can stand beside its label. The slot drops it at ui_ams_slot_detach_layers().
void ui_ams_slot_move_tool_badge_to_layer(lv_obj_t* obj, lv_obj_t* labels_layer);

/// Draw the slot's spool at @p spool_size px, its container sized to hold it.
// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_spool_size(lv_obj_t* obj, int32_t spool_size);

/// Size the slot's number badge: @p d px tall and at least as wide, a ring round its number
/// in @p font. A @p d of 0 or a null @p font keeps the theme's for that part. The number's drawn
/// glyphs stand in the middle of the ring at every size.
// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_badge_size(lv_obj_t* obj, int32_t d, const lv_font_t* font);

/// Show the "+" of an empty lane and its error dot on the slot's number badge, for a view
/// that draws the lane's spool itself. A @p hollow badge is outlined, a ring round its number:
/// the mark of a bay with no spool where the view draws none.
// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_badge_marks(lv_obj_t* obj, bool plus, bool error,
                                 helix::SlotError::Severity severity, bool hollow = false);

/// The slot's material label, wherever it is parented, or nullptr.
// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_material_label(lv_obj_t* obj);

/// Hide the slot's own leader line, for a view that draws the leaders itself.
// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_hide_leader(lv_obj_t* obj);

/// The slot's spool container, the box its spool graphic stands in, or nullptr.
// NAMESPACE_OK: the widget's C API, beside its siblings
lv_obj_t* ui_ams_slot_get_spool_container(lv_obj_t* obj);

/// Reparents the slot's badge onto @p badge_layer at its spool corner, held
/// inside the layer's laid-out width. Call lv_obj_update_layout() on the layer
/// first; a layer with no width yet leaves the badge at the corner.
void ui_ams_slot_move_badge_to_layer(lv_obj_t* obj, lv_obj_t* badge_layer, int32_t slot_center_x);

/**
 * @brief Set pulsing animation state for a slot (during loading operations)
 *
 * When enabled, the spool_container border pulses continuously to indicate
 * the slot is the target of an ongoing operation (loading/unloading).
 * When disabled, restores the border to its static state (highlighted if active,
 * hidden if not).
 *
 * @param obj     The ams_slot widget
 * @param pulsing true to start continuous pulse, false to stop
 */
void ui_ams_slot_set_pulsing(lv_obj_t* obj, bool pulsing);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus
#include <string>

/// The whole text the slot's material label shows, before any ellipsis its width cuts it to
/// (the label's own text then holds the cut form); "" without one.
// NAMESPACE_OK: the widget's C API, beside its siblings
std::string ui_ams_slot_get_material_text(lv_obj_t* obj);

/// The whole text the slot's material label reads in @p short_form or not
/// (ui_ams_slot_set_label_short()), whichever it shows now.
// NAMESPACE_OK: the widget's C API, beside its siblings
std::string ui_ams_slot_get_material_text(lv_obj_t* obj, bool short_form);

/// Whether the slot shows a badge for a lane that carries several tools.
// NAMESPACE_OK: the widget's C API, beside its siblings
bool ui_ams_slot_shows_multi_tool_badge(lv_obj_t* obj);

/// A multi-tool lane's badge reads "T2 +" in @p compact, "T2 +2" otherwise: a layout that cannot
/// give the full badge its room asks for the short one. False, and nothing changed, for a lane
/// whose badge is not a multi-tool one.
// NAMESPACE_OK: the widget's C API, beside its siblings
bool ui_ams_slot_set_tool_compact(lv_obj_t* obj, bool compact);

/// A label spread over a drawn unit reads its short form in @p short_form, for a row too tight
/// for whole names; the lane card keeps the whole name.
// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_label_short(lv_obj_t* obj, bool short_form);

/// The short form the slot's unit gives its @p material (filament::short_labels(), kept apart
/// from its neighbours'); a material it was not given for reads its own grade.
// NAMESPACE_OK: the widget's C API, beside its siblings
void ui_ams_slot_set_short_material(lv_obj_t* obj, const std::string& material,
                                    const std::string& short_text);
#endif
