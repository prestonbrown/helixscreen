// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file frame_contain_fit.h
 * @brief Where a rendered frame lands when a crop of it is contain-fit into a box.
 *
 * Both G-code renderers draw their frame scaled into another surface's area
 * (the home tile), cropped to the model. This is the one placement rule they
 * share: the crop shows whole, centered, at one scale on both axes, and the
 * caller clips the draw to the destination.
 */

#pragma once

#include "lvgl.h"

#include <algorithm>
#include <cstdint>

namespace helix::gcode {

/// A scaled image draw: the image's unscaled area and its scale.
struct ContainPlacement {
    /// Where the whole source image goes, unscaled size, scaled about its top-left.
    lv_area_t coords{};
    /// LV_SCALE_NONE-based scale for both axes.
    int32_t scale = LV_SCALE_NONE;
    /// False when the crop or the destination is empty: draw nothing.
    bool valid = false;
};

/**
 * @brief Place a @p src_w x @p src_h image so its @p crop is contain-fit into @p dest.
 *
 * The crop's corner lands where a centered, aspect-kept copy of the crop
 * starts; the rest of the image spills outside @p dest, which the caller
 * clips. Draw with pivot (0, 0) and scale_x = scale_y = scale.
 */
inline ContainPlacement contain_fit_crop(const lv_area_t& crop, int32_t src_w, int32_t src_h,
                                         const lv_area_t& dest) {
    ContainPlacement out;
    const int32_t dest_w = lv_area_get_width(&dest);
    const int32_t dest_h = lv_area_get_height(&dest);
    const int32_t crop_w = lv_area_get_width(&crop);
    const int32_t crop_h = lv_area_get_height(&crop);
    if (dest_w <= 0 || dest_h <= 0 || crop_w <= 0 || crop_h <= 0 || src_w <= 0 || src_h <= 0) {
        return out;
    }
    out.scale = std::max<int32_t>(
        1, std::min(dest_w * LV_SCALE_NONE / crop_w, dest_h * LV_SCALE_NONE / crop_h));
    const int32_t shown_w = crop_w * out.scale / LV_SCALE_NONE;
    const int32_t shown_h = crop_h * out.scale / LV_SCALE_NONE;
    const int32_t x = dest.x1 + (dest_w - shown_w) / 2 - crop.x1 * out.scale / LV_SCALE_NONE;
    const int32_t y = dest.y1 + (dest_h - shown_h) / 2 - crop.y1 * out.scale / LV_SCALE_NONE;
    out.coords = {x, y, x + src_w - 1, y + src_h - 1};
    out.valid = true;
    return out;
}

} // namespace helix::gcode
