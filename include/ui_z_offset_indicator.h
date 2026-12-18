// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/// @file ui_z_offset_indicator.h
/// @brief Visual nozzle-over-bed cross-section indicator for z-offset adjustment

#pragma once

#include "lvgl/lvgl.h"

/// @brief Set the z-offset value to display (animated transition)
/// @param obj The z_offset_indicator widget
/// @param microns Z-offset in microns. Negative = closer to bed. Any value is
///        accepted: the scale auto-ranges through a ladder from ±0.10mm up to
///        ±10mm, and values past that pin to the end of the largest scale.
void ui_z_offset_indicator_set_value(lv_obj_t* obj, int microns);

namespace helix::ui {
/// @brief The value the indicator shows, or moves toward while animating, in microns
int z_offset_indicator_value(lv_obj_t* obj);
/// @brief The Z the tape's ruler spans from top to bottom, in microns, which its
///        step zoom sets; 0 for an indicator not in tape mode
int z_offset_indicator_tape_span(lv_obj_t* obj);
/// @brief Whether the tape draws its range note; false for an indicator not in tape mode
bool z_offset_indicator_range_shown(lv_obj_t* obj);
} // namespace helix::ui

/// @brief Flash a direction arrow (fades out over 400ms)
/// @param obj The z_offset_indicator widget
/// @param direction +1 for farther/up arrow, -1 for closer/down arrow
void ui_z_offset_indicator_flash_direction(lv_obj_t* obj, int direction);

/// @brief Register the <z_offset_indicator> widget with the LVGL XML system
/// Must be called before any XML files using <z_offset_indicator> are parsed.
///
/// Attributes: bind_microns (int subject, microns) places the value.
/// mode="tape" draws the Z adjuster's tape instead of the auto-ranging meter: a
/// fixed nozzle over a scrolling ruler (src/ui/calibration/z_offset_tape.h),
/// zoomed by bind_step_microns (int subject, the selected step size in microns),
/// with the bed estimated from bind_estimate (int subject, microns;
/// ztape::kNoEstimate for none). bed="none" leaves the bed and paper out, for an
/// adjustment with no paper test under it (a live babystep, a resume height).
/// bind_range_shown (int subject) leaves the range note out while it is 0, for
/// a box too short to spare its row.
void ui_z_offset_indicator_register(void);
