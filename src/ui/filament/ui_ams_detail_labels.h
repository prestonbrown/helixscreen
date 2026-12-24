// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// What ui_ams_detail.cpp and ui_ams_detail_labels.cpp share: the unit view's label, tick and
// lane-number layout over a drawn unit, and the small helpers both lay the unit out with.

#include "ui_ams_slot_layout.h"
#include "ui_widget_ref.h"

#include "ams_tray_projection.h"
#include "lvgl/lvgl.h"

#include <algorithm>
#include <cstdint>

namespace helix {
struct AmsSystemInfo;
}

namespace helix::ui::ams_detail_layout {

// Defined in ui_ams_detail.cpp.

/// Centre of the slot's spool graphic, in coordinates relative to @p origin.
bool spool_centre(lv_obj_t* slot, lv_point_t origin, float& x, float& y, int32_t& size);
/// Clears @p obj's translate, so it is measured where its layout put it.
void clear_translate(lv_obj_t* obj);
/// Whether the shown unit stands in a physical tray.
bool unit_has_physical_tray();
/// Whether @p unit_index stands in a physical tray: the backend's own feeders have one, or the
/// unit is one a shell identifies.
bool unit_has_physical_tray(int unit_index);
/// Whether the unit view draws a tray (3D spools) under its spools.
bool draws_tray();
/// The unit a view shows: the whole-backend view of a one-unit system counts as that unit.
int view_unit(const helix::AmsSystemInfo& info, int unit_index);
/// Where the unit view stands the unit's own drawing (enclosed with a @p dryer) for its
/// @p lanes: its geometry, or null when the tray draws the unit.
const tray::UnitArtGeom* unit_view_art_geom(const helix::AmsSystemInfo& info, int unit_index,
                                            int lanes, bool dryer);
/// Whether the unit view stands @p unit_index's own drawing over its @p lanes, open or enclosed:
/// the drawing then stands its environment pill at its foot, out of the spools' row.
bool unit_view_draws_art(const helix::AmsSystemInfo& info, int unit_index, int lanes);
/// Takes the user's colors for the unit the drawn tray shows, and repaints the tray when they
/// change.
void refresh_tray_colors();

// Defined in ui_ams_detail_labels.cpp.

/// The unit ams_detail_create_slots() lays out, which a spool size cap is kept for.
/// @p path_art: the unit is tray-drawn and its path draws its selector, which needs room.
void set_layout_unit(int unit_index, lv_obj_t* view, bool path_art);
/// The spools are drawn at @p size: a cap within a pixel of it becomes it.
void note_drawn_spool_size(int32_t size);
/// The rows the labels over a drawn unit's @p count slots take, estimated at the slots' pitch
/// in @p layout across @p slot_area, to reserve their height.
int over_lane_label_rows(const helix::ui::WidgetRef slot_widgets[], int count,
                         const AmsSlotLayout& layout, lv_obj_t* slot_area);
/// The face the labels over a unit in @p view's column take, at the view scale's label size;
/// the theme's small text where @p view stands in no unit view's column.
const lv_font_t* leader_label_font(lv_obj_t* view);
/// A lane number badge over a unit's drawing, sized by the view scale: its height (and least
/// width) and the face of its number. A zero height where @p view stands in no unit view's
/// column: the theme's badge applies.
struct LaneBadgeLook {
    int32_t d = 0;
    const lv_font_t* font = nullptr;
};
LaneBadgeLook lane_badge_look(lv_obj_t* view);
/// How far below where a lane's tube leaves a drawn unit's bottom edge its sensor band stands.
int32_t art_lane_band_drop();
/// Marks each lane of the unit view's art as its slot shows it.
void refresh_unit_view_marks();
/// Draws the unit view's art from the current system info: its lanes and the unit's colors.
void refresh_unit_view_art();
/// Lays the labels over the unit out from s_tray; returns the highest top any reaches,
/// INT32_MAX with none.
int32_t place_unit_labels();
/// Over the art each lane's tool badge stands just right of its label, off the drawing.
void place_tool_badges();
/// Forgets the label rows and spool size kept for the unit on show, so the next layout sizes the
/// drawing as a fresh open would: for a change that alters how many rows the labels need.
void forget_layout_memory();
/// A lane's spool changed what it shows: the labels and the art's marks follow.
void unit_view_lane_changed(void* user);
/// The label rows kept over a drawn unit, for the unit, lane count and screen size they were
/// kept for: rows measured on another screen are not this one's.
struct LabelRowMemory {
    int unit = 0;
    int lanes = 0;
    int32_t screen_w = 0;
    int32_t screen_h = 0;
    int rows = 0;
    int32_t row_h = 0;
};

/// The top of the room kept over drawn unit @p unit's @p lanes labels, their nearest row's
/// bottom at @p label_bottom: every row its labels have needed since @p memory was kept for that
/// unit, lane count and screen (two at least where its lanes alternate; @p rows_shown now), each
/// as tall as the tallest it has been (@p row_h now). Kept whichever lanes show a label, so none
/// moves the unit; a new unit, lane count or screen size starts @p memory over.
int32_t reserved_labels_top(LabelRowMemory& memory, int unit, int lanes, int32_t label_bottom,
                            int rows_shown, int32_t row_h);

/// What shows of @p obj: its box cut to every clipping ancestor's (one without
/// LV_OBJ_FLAG_OVERFLOW_VISIBLE) up to the view's column. False where nothing of it shows.
bool shown_area(lv_obj_t* obj, lv_area_t& out);

/// The column of the unit view @p from stands in.
lv_obj_t* view_column(lv_obj_t* from);
/// How wide @p label's text shows.
int32_t shown_text_width(lv_obj_t* label);

} // namespace helix::ui::ams_detail_layout
