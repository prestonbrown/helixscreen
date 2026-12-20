// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file filament_ink.h
 * @brief How a multi-color filament is painted along a tube: the one rule.
 *
 * A lane's colors and mode (SlotInfo::multi_color_hexes, ::color_mode) become a
 * FilamentInk. The tube stroker paints the filament inside a tube from it:
 *   - coaxial: the colors sit side by side across the strand and the pattern
 *     makes one full turn every kInkPeriodPx of path length;
 *   - gradient: the colors fade into one another along the path, one color per
 *     kInkPeriodPx;
 *   - solid (or one color): not an ink at all; the tube paints as it always did.
 */

#include <cstdint>
#include <string>

namespace helix::ui {

inline constexpr int kInkMaxColors = 8;
/// Path length of one full turn (coaxial) or one color step (gradient) at a tube
/// gauge of kInkRefGauge (a 4 px strand); other gauges scale it in proportion.
inline constexpr float kInkPeriodPx = 60.0f;
inline constexpr int32_t kInkRefGauge = 6;

enum class InkMode : uint8_t { Solid, Gradient, Coaxial };

struct FilamentInk {
    InkMode mode = InkMode::Solid;
    uint8_t count = 0;
    uint32_t rgb[kInkMaxColors] = {};

    /// True when the filament paints in more than one color.
    bool multi() const {
        return mode != InkMode::Solid && count >= 2;
    }
    bool operator==(const FilamentInk& o) const;
    bool operator!=(const FilamentInk& o) const {
        return !(*this == o);
    }
};

/// The ink for a slot's color list ("#RRGGBB,#RRGGBB,...") and mode string
/// (helix::color_mode): Solid unless the list holds 2+ colors and the mode names
/// gradient or coaxial. Colors past kInkMaxColors are dropped.
FilamentInk make_ink(const std::string& colors_csv, const std::string& mode);

/// The period for a tube of @p gauge: kInkPeriodPx scaled by gauge / kInkRefGauge.
float ink_period(int32_t gauge);

/// Coaxial: the color of column @p x (0..@p width-1) of the strand at path distance
/// @p s, for a turn every @p period. Color i fills the stretch [i, i+1) of
/// v = x*n/width + (s mod period)/period*n, taken mod n; a column spans one pixel of v
/// and shows the colors it covers in proportion, so band edges are antialiased.
/// Returns 0xRRGGBB.
uint32_t ink_coaxial_rgb(const FilamentInk& ink, int32_t x, int32_t width, float s, float period);

/// Gradient: the color at path distance @p s, fading from each color to the next
/// (and the last to the first) over one @p period. Returns 0xRRGGBB.
uint32_t ink_gradient_rgb(const FilamentInk& ink, float s, float period);

} // namespace helix::ui
