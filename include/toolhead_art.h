// SPDX-License-Identifier: GPL-3.0-or-later
/// @file toolhead_art.h
/// @brief Baked toolhead drawings, composed once per style, size and filament colour.

#pragma once

#include "lvgl/lvgl.h"
#include "toolhead_style.h"
#include "unit_colors.h"

#include <cstdint>
#include <optional>

namespace helix::ui {

/// One baked head, from src/rendering/toolhead_art_gen.cpp.
struct ToolheadArt {
    ToolheadStyle style;
    const char* id;
    float aspect; ///< width over height
    float tip_x;  ///< the nozzle tip's column, as a share of the width
    float tip_y;  ///< the nozzle tip's row, as a share of the height
    float height; ///< drawn height as a share of the nominal height, so heads keep their real sizes
    float entry_x; ///< the filament entry's column, as a share of the width
    float entry_y; ///< the filament entry's row, as a share of the height
    /// The region masks a printed head bakes (unit_color_mask_bit, at UnitArtDepth::Back): its
    /// body is one layer. 0 for a stock head, which keeps its real colors.
    uint8_t color_regions = 0;
    /// Each region's color in the drawing, 0xRRGGBB in UnitColorRegion order; 0 where none.
    uint32_t color_defaults[3] = {};
};
extern const ToolheadArt kToolheadArt[];
extern const int kToolheadArtCount;

/// The art for @p style, or nullptr when the style keeps its vector renderer.
const ToolheadArt* toolhead_art_for(ToolheadStyle style);

struct ToolheadArtRect {
    int32_t x, y, w, h;
};
/// Where a head draws: art.height times 8 scale units tall, centred on @p nozzle_y, nozzle tip on
/// @p cx.
ToolheadArtRect toolhead_art_rect(const ToolheadArt& art, int32_t cx, int32_t nozzle_y,
                                  int32_t scale);

/// Where the filament enters a head drawn by toolhead_art_rect(), in display coordinates.
struct ToolheadArtPoint {
    int32_t x, y;
};
ToolheadArtPoint toolhead_art_entry(const ToolheadArt& art, int32_t cx, int32_t nozzle_y,
                                    int32_t scale);

/// Paints @p tint through @p mask, then @p shade, over @p body. All are ARGB8888, @p w by @p h.
/// A near-black @p tint is then held light enough to stand off a dark background.
void toolhead_art_compose(uint8_t* body, const uint8_t* mask, const uint8_t* shade, int32_t w,
                          int32_t h, lv_color_t tint);

/// Draws @p style's art as one image, its color regions filled with @p colors where the head
/// bakes them (unit_color_layers). False when the style has none or its files cannot load.
bool draw_toolhead_art(lv_layer_t* layer, ToolheadStyle style, int32_t cx, int32_t nozzle_y,
                       std::optional<lv_color_t> filament, int32_t scale, lv_opa_t opa,
                       const UnitColors& colors = {});

/// How many images have been composed since start; a redraw of a known head adds none.
unsigned toolhead_art_build_count();

} // namespace helix::ui
