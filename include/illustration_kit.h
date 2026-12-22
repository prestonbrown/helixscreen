// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The shared pieces of HelixScreen's drawn instructions: float drawing primitives over an
// lv_layer_t, and the props a scene is put together from (a filament strand, a PTFE tube, a
// caliper). A scene is a custom XML widget whose draw callback places props; it owns its
// layout and its animation, and never the look of a prop.

#include "lvgl/lvgl.h"

#include <cstdint>

namespace helix::ui::illustration {

struct Pt {
    float x = 0.0f;
    float y = 0.0f;
};

void fill_rect(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
               lv_opa_t opa = LV_OPA_COVER, float radius = 0.0f);
void outline_rect(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
                  int32_t width, float radius = 0.0f);
void fill_triangle(lv_layer_t* layer, Pt a, Pt b, Pt c, lv_color_t color,
                   lv_opa_t opa = LV_OPA_COVER);
/// fill_rect() on whole pixels, both corners inside: the coordinates are cut down to
/// integers, for a drawing laid out against the edges of an lv_area_t.
void fill_pixels(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
                 lv_opa_t opa = LV_OPA_COVER, int32_t radius = 0);
void fill_circle(lv_layer_t* layer, Pt center, float r, lv_color_t color);
/// @p dash > 0 draws dashes that long with gaps the same.
void stroke(lv_layer_t* layer, Pt a, Pt b, lv_color_t color, int32_t width,
            lv_opa_t opa = LV_OPA_COVER, int32_t dash = 0);
/// stroke() with round ends, which join into a smooth polyline.
void stroke_round(lv_layer_t* layer, Pt a, Pt b, lv_color_t color, int32_t width,
                  lv_opa_t opa = LV_OPA_COVER);
/// One line of text, centered on @p center. LVGL copies @p text.
void text_centered(lv_layer_t* layer, const char* text, Pt center, const lv_font_t* font,
                   lv_color_t color);

/// A vertical strand from @p y1 down to @p y2, with ticks along it at @p tick_pitch, moved
/// down by @p shift: the ticks are what shows a plain strand moving. A pitch of 0 draws none.
void filament(lv_layer_t* layer, float cx, float y1, float y2, float width, float tick_pitch,
              float shift, lv_color_t color);
/// A vertical see-through PTFE tube, its rim at @p y1. Draw the strand first.
void ptfe_tube(lv_layer_t* layer, float cx, float y1, float y2, float width);

/// A caliper held upright beside a strand, both jaws pointing left at it. The fixed jaw
/// measures from @p zero_y; the sliding one from @p jaw_y above it, with the display on it.
struct Caliper {
    float tip_x = 0.0f;  ///< where the jaws end
    float beam_x = 0.0f; ///< the beam's left edge
    float zero_y = 0.0f;
    float jaw_y = 0.0f;
    float top_y = 0.0f;   ///< the beam's upper end
    float right_x = 0.0f; ///< the display's right edge
    const char* readout = "";
};
/// How tall the display is, which is what the scene leaves free above the highest jaw_y.
[[nodiscard]] float caliper_display_height(const lv_font_t* font);
void caliper(lv_layer_t* layer, const Caliper& c, const lv_font_t* font);

/// 0 to 1 and back over a loop of @p period_ms: opens over the first 30%, holds, closes over
/// the last 10%. Time past the period wraps.
[[nodiscard]] float open_hold_close(uint32_t t_ms, uint32_t period_ms);

} // namespace helix::ui::illustration
