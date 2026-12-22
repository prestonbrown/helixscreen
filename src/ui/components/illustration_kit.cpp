// SPDX-License-Identifier: GPL-3.0-or-later
#include "illustration_kit.h"

#include "theme_manager.h"

#include <algorithm>
#include <cmath>

namespace helix::ui::illustration {

namespace {

lv_point_precise_t precise(Pt p) {
    return {static_cast<lv_value_precise_t>(p.x), static_cast<lv_value_precise_t>(p.y)};
}

lv_area_t area_of(float x1, float y1, float x2, float y2) {
    return {static_cast<int32_t>(std::lround(x1)), static_cast<int32_t>(std::lround(y1)),
            static_cast<int32_t>(std::lround(x2)) - 1, static_cast<int32_t>(std::lround(y2)) - 1};
}

float smoothstep(float u) {
    u = std::clamp(u, 0.0f, 1.0f);
    return u * u * (3.0f - 2.0f * u);
}

void fill_area(lv_layer_t* layer, const lv_area_t& area, lv_color_t color, lv_opa_t opa,
               int32_t radius) {
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = color;
    dsc.bg_opa = opa;
    dsc.radius = radius;
    lv_draw_rect(layer, &dsc, &area);
}

void draw_line(lv_layer_t* layer, Pt a, Pt b, lv_color_t color, int32_t width, lv_opa_t opa,
               int32_t dash, bool round_ends) {
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = color;
    dsc.width = width;
    dsc.opa = opa;
    dsc.dash_width = dash;
    dsc.dash_gap = dash;
    dsc.round_start = round_ends ? 1 : 0;
    dsc.round_end = round_ends ? 1 : 0;
    dsc.p1 = precise(a);
    dsc.p2 = precise(b);
    lv_draw_line(layer, &dsc);
}

} // namespace

void fill_rect(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
               lv_opa_t opa, float radius) {
    if (x2 <= x1 || y2 <= y1) {
        return;
    }
    fill_area(layer, area_of(x1, y1, x2, y2), color, opa, static_cast<int32_t>(radius));
}

void fill_pixels(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
                 lv_opa_t opa, int32_t radius) {
    fill_area(layer,
              {static_cast<int32_t>(x1), static_cast<int32_t>(y1), static_cast<int32_t>(x2),
               static_cast<int32_t>(y2)},
              color, opa, radius);
}

void outline_rect(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
                  int32_t width, float radius) {
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_opa = LV_OPA_TRANSP;
    dsc.border_color = color;
    dsc.border_width = width;
    dsc.border_opa = LV_OPA_COVER;
    dsc.radius = static_cast<int32_t>(radius);
    const lv_area_t area = area_of(x1, y1, x2, y2);
    lv_draw_rect(layer, &dsc, &area);
}

void fill_triangle(lv_layer_t* layer, Pt a, Pt b, Pt c, lv_color_t color, lv_opa_t opa) {
    lv_draw_triangle_dsc_t dsc;
    lv_draw_triangle_dsc_init(&dsc);
    dsc.color = color;
    dsc.opa = opa;
    dsc.p[0] = precise(a);
    dsc.p[1] = precise(b);
    dsc.p[2] = precise(c);
    lv_draw_triangle(layer, &dsc);
}

void fill_circle(lv_layer_t* layer, Pt center, float r, lv_color_t color) {
    fill_rect(layer, center.x - r, center.y - r, center.x + r, center.y + r, color, LV_OPA_COVER,
              LV_RADIUS_CIRCLE);
}

void stroke(lv_layer_t* layer, Pt a, Pt b, lv_color_t color, int32_t width, lv_opa_t opa,
            int32_t dash) {
    draw_line(layer, a, b, color, width, opa, dash, false);
}

void stroke_round(lv_layer_t* layer, Pt a, Pt b, lv_color_t color, int32_t width, lv_opa_t opa) {
    draw_line(layer, a, b, color, width, opa, 0, true);
}

void text_centered(lv_layer_t* layer, const char* text, Pt center, const lv_font_t* font,
                   lv_color_t color) {
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    dsc.text = text;
    dsc.text_local = 1;
    dsc.font = font;
    dsc.color = color;
    dsc.align = LV_TEXT_ALIGN_CENTER;
    lv_point_t size;
    lv_text_get_size(&size, text, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const float half_w = static_cast<float>(size.x) / 2.0f + 1.0f;
    const float half_h = static_cast<float>(size.y) / 2.0f;
    const lv_area_t area =
        area_of(center.x - half_w, center.y - half_h, center.x + half_w, center.y + half_h);
    lv_draw_label(layer, &dsc, &area);
}

void filament(lv_layer_t* layer, float cx, float y1, float y2, float width, float tick_pitch,
              float shift, lv_color_t color) {
    const float half = width / 2.0f;
    fill_rect(layer, cx - half, y1, cx + half, y2, color);
    if (tick_pitch <= 0.0f) {
        return;
    }
    const lv_color_t shade = lv_color_darken(color, LV_OPA_40);
    for (float y = y1 + std::fmod(shift, tick_pitch); y < y2; y += tick_pitch) {
        fill_rect(layer, cx - half, y, cx + half, std::min(y + 2.0f, y2), shade);
    }
}

void ptfe_tube(lv_layer_t* layer, float cx, float y1, float y2, float width) {
    const float half = width / 2.0f;
    const lv_color_t wall = theme_manager_get_color("text");
    const float wall_w = std::max(2.0f, width * 0.16f);
    fill_rect(layer, cx - half, y1, cx + half, y2, wall, LV_OPA_20);
    fill_rect(layer, cx - half, y1, cx - half + wall_w, y2, wall, LV_OPA_60);
    fill_rect(layer, cx + half - wall_w, y1, cx + half, y2, wall, LV_OPA_60);
}

float caliper_display_height(const lv_font_t* font) {
    return static_cast<float>(lv_font_get_line_height(font)) + 12.0f;
}

void caliper(lv_layer_t* layer, const Caliper& c, const lv_font_t* font) {
    const lv_color_t steel = theme_manager_get_color("text_muted");
    const lv_color_t steel_dk = lv_color_darken(steel, LV_OPA_30);
    const float beam_w = std::max(8.0f, (c.right_x - c.beam_x) * 0.16f);
    const float jaw_h = beam_w * 1.6f;

    // The beam and its scale.
    fill_rect(layer, c.beam_x, c.top_y, c.beam_x + beam_w, c.zero_y + jaw_h, steel_dk);
    for (float y = c.zero_y - 6.0f; y > c.top_y + 2.0f; y -= 6.0f) {
        fill_rect(layer, c.beam_x + beam_w * 0.55f, y, c.beam_x + beam_w, y + 1.0f, steel);
    }
    // Each jaw's flat edge is the measuring one; it tapers to the tip on the other side.
    fill_rect(layer, c.beam_x, c.zero_y, c.beam_x + beam_w, c.zero_y + jaw_h, steel);
    fill_triangle(layer, {c.tip_x, c.zero_y}, {c.beam_x + 1.0f, c.zero_y},
                  {c.beam_x + 1.0f, c.zero_y + jaw_h}, steel);
    fill_triangle(layer, {c.tip_x, c.jaw_y}, {c.beam_x + 1.0f, c.jaw_y - jaw_h},
                  {c.beam_x + 1.0f, c.jaw_y}, steel);
    // The slider with its display.
    const float box_top = c.jaw_y - caliper_display_height(font);
    fill_rect(layer, c.beam_x, box_top, c.right_x, c.jaw_y, steel, LV_OPA_COVER, 4.0f);
    fill_rect(layer, c.beam_x + 4.0f, box_top + 4.0f, c.right_x - 4.0f, c.jaw_y - 4.0f,
              theme_manager_get_color("screen_bg"), LV_OPA_COVER, 2.0f);
    text_centered(layer, c.readout, {(c.beam_x + c.right_x) / 2.0f, (box_top + c.jaw_y) / 2.0f},
                  font, theme_manager_get_color("text"));
}

float open_hold_close(uint32_t t_ms, uint32_t period_ms) {
    const float u = static_cast<float>(t_ms % period_ms) / static_cast<float>(period_ms);
    if (u < 0.3f) {
        return smoothstep(u / 0.3f);
    }
    return u < 0.9f ? 1.0f : smoothstep((1.0f - u) / 0.1f);
}

} // namespace helix::ui::illustration
