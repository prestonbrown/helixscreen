// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

namespace helix::test {

/// Whether @p label is capped at one line with lv_label_set_max_lines() and
/// sized by its content, so the cap decides its height. An explicit height or a
/// max_height would make the cap do nothing, so either fails the check.
inline bool held_to_one_line(lv_obj_t* label) {
    return label && lv_label_get_max_lines(label) == 1 &&
           lv_obj_get_style_height(label, LV_PART_MAIN) == LV_SIZE_CONTENT &&
           lv_obj_get_style_max_height(label, LV_PART_MAIN) == LV_COORD_MAX;
}
} // namespace helix::test
