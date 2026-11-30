// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "filament_motion.h"
#include "lvgl/lvgl.h"
#include "toolhead_style.h"

#include <cstdint>

/**
 * @file ui_filament_motion_glyph.h
 * @brief <filament_motion_glyph>: a toolhead fed by a filament column on which
 *        chevrons stream while a manual Extrude or Retract runs.
 *
 *   <filament_motion_glyph bind_motion="filament_manual_motion"
 *                          style_line_color="#info" style_border_color="#text_muted"
 *                          style_bg_color="#text_muted"/>
 *
 * - `bind_motion`: int subject holding a helix::FilamentMotion. Idle shows the
 *   column with no chevrons; Extrude streams them down into the toolhead and
 *   Retract back up. With animations off they stand still, pointing the way
 *   the filament moves.
 * - `style_line_color`: the chevrons. `style_border_color`: the tube walls.
 *   `style_bg_color`: the filament in the tube and the toolhead (the widget
 *   paints no background of its own).
 *
 * The toolhead is the user's configured style, scaled to fit the lower part of
 * the box; the column fills the rest above it and is painted over the head down
 * to the head's filament inlet.
 */
namespace helix::ui {

/// Where the glyph draws its head and the column feeding it, in display coordinates.
struct MotionGlyphLayout {
    int32_t head_x;     ///< the head's nozzle column, as draw_nozzle_for_style() takes it
    int32_t nozzle_y;   ///< the head's nozzle row
    int32_t scale;      ///< the head's draw scale
    int32_t column_x;   ///< the filament column, on the head's inlet
    int32_t column_top; ///< where the column starts, inside the box's top edge
    int32_t inlet_y;    ///< where the column ends: the head's filament inlet
    int32_t gauge;      ///< the tube's width
};

/// The layout for a @p style head in content box @p box: the head as large as the
/// lower part of the box allows, centered, with the column ending on its inlet.
MotionGlyphLayout filament_motion_glyph_layout(ToolheadStyle style, const lv_area_t& box);

void register_filament_motion_glyph_widget();

/// Set the motion directly, for a glyph with no subject bound.
void filament_motion_glyph_set_motion(lv_obj_t* obj, helix::FilamentMotion motion);

/// Draw the column in @p rgb; kNoFilamentPaint keeps the neutral style colors.
void filament_motion_glyph_set_color(lv_obj_t* obj, uint32_t rgb);

/// The color @p obj draws, kNoFilamentPaint when none is known.
uint32_t filament_motion_glyph_color(lv_obj_t* obj);

/// The motion @p obj (a <filament_motion_glyph>) shows.
helix::FilamentMotion filament_motion_glyph_motion(lv_obj_t* obj);

/// Whether the glyph's chevrons are animating (an lv_anim is running on it).
bool filament_motion_glyph_animating(lv_obj_t* obj);

} // namespace helix::ui
