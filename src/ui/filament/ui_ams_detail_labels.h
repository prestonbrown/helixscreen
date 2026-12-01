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
/// A lane's spool changed what it shows: the labels and the art's marks follow.
void unit_view_lane_changed(void* user);
/// How far the environment pill at @p pill must rise to stand @p gap clear above @p keep_out
/// standing below it, where the two overlap, each side grown by @p gap: never past @p top, and
/// 0 where they do not overlap or @p keep_out stands higher than the pill.
int32_t env_pill_lift(const lv_area_t& pill, const lv_area_t& keep_out, int32_t gap, int32_t top);

/// The room the environment pill takes over a drawn unit: the labels' row, right-justified.
struct EnvPillRoom {
    lv_area_t view{}; ///< what shows of the unit view: the pill stands wholly inside it
    int32_t gap = 0;  ///< the pill keeps this far from all of them
    const lv_area_t* keep_out = nullptr; ///< labels' texts and leaders, @p keep_out_n of them
    int keep_out_n = 0;
};

/// Where the environment pill @p w by @p h stands over a drawn unit: in the labels' row, its
/// right edge a gap inside @p room.view's, its bottom a gap above the unit's highest point in the
/// view (@p unit_top(x1, x2) over the view's columns, INT32_MAX where it draws nothing), so no
/// label coming or going moves it. Too tall for that room, it comes down from the view's top
/// onto the unit's top corner by up to half its height. It stays wholly inside @p room.view and
/// a gap clear of every keep-out. False, @p out untouched, where the view is too narrow for it,
/// the unit draws nothing, it would come down further, or a keep-out stands in its way.
template <typename UnitTop>
bool env_pill_over_unit(int32_t w, int32_t h, const EnvPillRoom& room, UnitTop unit_top,
                        lv_area_t& out) {
    // A gap clear of something is @p room.gap pixels between the two.
    const int32_t x2 = room.view.x2 - room.gap;
    const int32_t x1 = x2 - w + 1;
    if (w <= 0 || h <= 0 || x1 < room.view.x1)
        return false;
    const int32_t under = unit_top(room.view.x1, room.view.x2);
    if (under == INT32_MAX)
        return false;
    const int32_t above = std::min(room.view.y2, under - room.gap - 1);
    const int32_t y2 = std::max(above, room.view.y1 + h - 1);
    if (y2 > std::min(room.view.y2, above + h / 2))
        return false;
    const lv_area_t spot{x1, y2 - h + 1, x2, y2};
    for (int i = 0; i < room.keep_out_n; ++i) {
        const lv_area_t& k = room.keep_out[i];
        if (k.x1 - room.gap <= spot.x2 && k.x2 + room.gap >= spot.x1 &&
            k.y1 - room.gap <= spot.y2 && k.y2 + room.gap >= spot.y1)
            return false;
    }
    out = spot;
    return true;
}

/// The top of the room kept over the drawn unit for its labels, their nearest row's bottom at
/// @p label_bottom: every row its labels have needed since the unit and its lane count were laid
/// out on this screen (two at least where its lanes alternate; @p rows_shown now), each as tall
/// as the tallest it has been (@p row_h now). Kept whichever lanes show a label, so none moves the
/// unit; a new unit, lane count or screen size starts over.
int32_t reserved_labels_top(int32_t label_bottom, int rows_shown, int32_t row_h);

/// What shows of @p obj: its box cut to every clipping ancestor's (one without
/// LV_OBJ_FLAG_OVERFLOW_VISIBLE) up to the view's column. False where nothing of it shows.
bool shown_area(lv_obj_t* obj, lv_area_t& out);

/// Stands the environment pill over a drawn unit where env_pill_over_unit() finds it room in the
/// labels' row, right-justified, else at its place by the unit's foot. Run
/// whenever the labels over the unit move.
void settle_env_pill();
/// LV_EVENT_SIZE_CHANGED on the environment pill: settles it again once the layout is done.
void env_pill_resized_cb(lv_event_t* e);

} // namespace helix::ui::ams_detail_layout
