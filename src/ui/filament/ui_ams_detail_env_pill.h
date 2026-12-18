// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// The unit view's environment pill: a floating overlay over the unit view, placed from what the
// tray's layout recorded about the unit it stands against (EnvPillPlan) by one writer,
// update_env_pill(), through the pure env_pill_spot().

#include "lvgl/lvgl.h"

#include <algorithm>
#include <cstdint>

namespace helix::ui::ams_detail_layout {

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

/// Where the tray's layout stands the environment pill, recorded for update_env_pill(): its
/// place against the unit, absolute as the pill's parent stood at @p frame. A parent that moves
/// since (the panel sliding in) carries the place with it. All zero until the tray lays a unit
/// out.
struct EnvPillPlan {
    bool valid = false;
    int32_t left = 0;         ///< its left edge at its place
    int32_t y = 0;            ///< its top there, or its bottom where @p from_bottom
    bool from_bottom = false; ///< it grows up from @p y, its foot staying put
    int32_t height = 0;       ///< its height there; 0 for its own
    bool in_view = false;     ///< held whole inside what shows of the unit view
    bool over_unit = false;   ///< over a drawn unit: in the labels' row where that holds it
    bool in_row = false;      ///< the unit view's row keeps its width beside the unit
    lv_point_t frame{0, 0};   ///< the pill's parent's content origin when the place was recorded
};

/// Where the environment pill @p w by @p h (its own height) stands, absolute: at @p plan's place
/// (inside @p view where it asks), in the labels' row over a drawn unit where @p labels gives it
/// room (env_pill_over_unit()), else risen @p gap clear of the bypass spool's kept room
/// @p bypass_room below it (env_pill_lift(), never past @p view's top). Reads nothing it
/// moves, so placing it again with the same inputs puts it in the same place.
template <typename UnitTop>
lv_area_t env_pill_spot(const EnvPillPlan& plan, int32_t w, int32_t h, const lv_area_t& view,
                        const EnvPillRoom* labels, UnitTop unit_top, const lv_area_t* bypass_room,
                        int32_t gap) {
    const int32_t ht = plan.height > 0 ? plan.height : h;
    int32_t x1 = plan.left;
    int32_t y2 = plan.from_bottom ? plan.y : plan.y + ht - 1;
    if (plan.in_view) {
        x1 = std::max(view.x1, std::min(x1, view.x2 - w + 1));
        y2 = std::max(view.y1 + ht - 1, std::min(y2, view.y2));
    }
    lv_area_t spot{x1, y2 - ht + 1, x1 + w - 1, y2};
    if (plan.over_unit && labels) {
        lv_area_t over;
        if (env_pill_over_unit(w, ht, *labels, unit_top, over))
            return over;
    }
    if (bypass_room) {
        const int32_t lift = env_pill_lift(spot, *bypass_room, gap, view.y1);
        spot.y1 -= lift;
        spot.y2 -= lift;
    }
    return spot;
}

/// Notes where @p pill's parent stands as @p plan is recorded, then places the pill: every
/// writer of a plan ends here.
void record_env_pill_plan(EnvPillPlan& plan, lv_obj_t* pill);
/// Places the environment pill from the tray's recorded plan, the labels over the unit and the
/// bypass spool's kept room, and keeps its width in the unit view's row where the plan asks.
/// The one writer of its place, hidden or shown; run whenever any of those moves.
void update_env_pill();
/// The unit view's row keeps @p pill's width beside the unit (@p in_row), or none.
void reserve_env_pill_room(lv_obj_t* pill, bool in_row);
/// LV_EVENT_SIZE_CHANGED on the environment pill: places it again once the layout is done.
void env_pill_resized_cb(lv_event_t* e);

} // namespace helix::ui::ams_detail_layout
