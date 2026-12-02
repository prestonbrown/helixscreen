// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_tip_forming_sketch.h"

#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "lvgl.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace helix::ui {

namespace {

lv_point_precise_t pt(float x, float y) {
    return {static_cast<lv_value_precise_t>(x), static_cast<lv_value_precise_t>(y)};
}

void fill_rect(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
               lv_opa_t opa, int32_t radius = 0) {
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.bg_color = color;
    dsc.bg_opa = opa;
    dsc.radius = radius;
    const lv_area_t area{static_cast<int32_t>(x1), static_cast<int32_t>(y1),
                         static_cast<int32_t>(x2), static_cast<int32_t>(y2)};
    lv_draw_rect(layer, &dsc, &area);
}

void fill_tri(lv_layer_t* layer, lv_point_precise_t a, lv_point_precise_t b, lv_point_precise_t c,
              lv_color_t color) {
    lv_draw_triangle_dsc_t dsc;
    lv_draw_triangle_dsc_init(&dsc);
    dsc.color = color;
    dsc.opa = LV_OPA_COVER;
    dsc.p[0] = a;
    dsc.p[1] = b;
    dsc.p[2] = c;
    lv_draw_triangle(layer, &dsc);
}

void stroke(lv_layer_t* layer, lv_point_precise_t a, lv_point_precise_t b, lv_color_t color,
            int32_t width, lv_opa_t opa = LV_OPA_COVER) {
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = color;
    dsc.width = width;
    dsc.opa = opa;
    dsc.round_start = 1;
    dsc.round_end = 1;
    dsc.p1 = a;
    dsc.p2 = b;
    lv_draw_line(layer, &dsc);
}

void fill_circle(lv_layer_t* layer, float cx, float cy, float r, lv_color_t color) {
    fill_rect(layer, cx - r, cy - r, cx + r, cy + r, color, LV_OPA_COVER, LV_RADIUS_CIRCLE);
}

bool content_box(lv_obj_t* obj, lv_area_t& coords, float& w, float& h) {
    lv_obj_get_content_coords(obj, &coords);
    w = static_cast<float>(lv_area_get_width(&coords));
    h = static_cast<float>(lv_area_get_height(&coords));
    return w > 0.0f && h > 0.0f;
}

// ---------------------------------------------------------------------------
// <tip_shape_sketch shape="0..3">: the end of an unloaded strand, lying left to
// right: 0 a clean taper, 1 a taper trailing a long hair, 2 a fat ribbed end,
// 3 a blob.
// ---------------------------------------------------------------------------

void draw_tip(lv_event_t* e) {
    auto* obj = lv_event_get_current_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    lv_area_t c;
    float w = 0.0f;
    float h = 0.0f;
    if (!content_box(obj, c, w, h)) {
        return;
    }
    const int shape = static_cast<int>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
    const lv_color_t body = theme_manager_get_color("text_muted");
    const lv_color_t edge = theme_manager_get_color("text");
    const lv_color_t shade = lv_color_darken(body, LV_OPA_40);

    const float x0 = static_cast<float>(c.x1);
    const float mid = static_cast<float>(c.y1) + h / 2.0f;
    const float half = std::min(h * 0.16f, w * 0.06f);
    const float body_end = x0 + w * 0.5f;
    fill_rect(layer, x0, mid - half, body_end, mid + half, body, LV_OPA_COVER);
    stroke(layer, pt(x0, mid - half * 0.45f), pt(body_end, mid - half * 0.45f), edge, 1, LV_OPA_50);

    switch (shape) {
    case 0: // clean taper
        fill_tri(layer, pt(body_end, mid - half), pt(x0 + w * 0.88f, mid), pt(body_end, mid + half),
                 body);
        break;
    case 1: { // taper, then a hair
        const float tip = x0 + w * 0.74f;
        fill_tri(layer, pt(body_end, mid - half), pt(tip, mid), pt(body_end, mid + half), body);
        const float step = (w * 0.98f - (tip - x0)) / 4.0f;
        float x = tip;
        float y = mid;
        for (int i = 0; i < 4; ++i) {
            const float ny = mid + ((i % 2 == 0) ? half * 0.35f : -half * 0.35f);
            stroke(layer, pt(x, y), pt(x + step, ny), body, 1);
            x += step;
            y = ny;
        }
        break;
    }
    case 2: { // fat and ribbed
        const float fat = half * 1.45f;
        const float end = x0 + w * 0.84f;
        fill_rect(layer, body_end, mid - fat, end, mid + fat, body, LV_OPA_COVER,
                  static_cast<int32_t>(fat * 0.5f));
        for (int i = 1; i <= 4; ++i) {
            const float rx = body_end + (end - body_end) * static_cast<float>(i) / 5.0f;
            stroke(layer, pt(rx, mid - fat + 1.0f), pt(rx, mid + fat - 1.0f), shade, 2);
        }
        break;
    }
    case 3: { // blob
        const float neck = x0 + w * 0.66f;
        fill_tri(layer, pt(body_end, mid - half), pt(neck, mid - half * 0.4f),
                 pt(body_end, mid + half), body);
        fill_tri(layer, pt(neck, mid - half * 0.4f), pt(neck, mid + half * 0.4f),
                 pt(body_end, mid + half), body);
        fill_circle(layer, x0 + w * 0.78f, mid, std::min(half * 2.0f, w * 0.12f), body);
        break;
    }
    default:
        break;
    }
}

void* tip_create(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    auto* parent = static_cast<lv_obj_t*>(lv_xml_state_get_parent(state));
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(obj, LV_OBJ_FLAG_EVENT_BUBBLE);
    lv_obj_add_event_cb(obj, draw_tip, LV_EVENT_DRAW_MAIN_END, nullptr);
    return obj;
}

void tip_apply(lv_xml_parser_state_t* state, const char** attrs) {
    auto* obj = static_cast<lv_obj_t*>(lv_xml_state_get_item(state));
    lv_xml_obj_apply(state, attrs);
    for (int i = 0; attrs[i] != nullptr; i += 2) {
        if (std::strcmp(attrs[i], "shape") == 0) {
            // The shape number itself is the user data; nothing to free with the widget.
            lv_obj_set_user_data(
                obj, reinterpret_cast<void*>(static_cast<intptr_t>(std::atoi(attrs[i + 1]))));
        }
    }
}

// ---------------------------------------------------------------------------
// <hotend_side_view bind_block=... bind_sink_bottom=... bind_sink_top=...
//                   bind_span_low=... bind_span_high=...>: a hotend drawn to scale,
// nozzle at the bottom, with the band the tip's cooling strokes run in. Every
// bound value is tenths of a mm above the nozzle tip.
// ---------------------------------------------------------------------------

struct SideView {
    int block = 0;
    int sink_bottom = 0;
    int sink_top = 0;
    int span_low = 0;
    int span_high = 0;
};

/// The nozzle's own length below the heater block, in tenths of a mm.
constexpr int kNozzleTenths = 50;
/// Room drawn above the heatsink, as a share of the drawing.
constexpr float kHeadroom = 0.08f;

void draw_side_view(lv_event_t* e) {
    auto* obj = lv_event_get_current_target_obj(e);
    auto* view = static_cast<SideView*>(lv_obj_get_user_data(obj));
    lv_layer_t* layer = lv_event_get_layer(e);
    lv_area_t c;
    float w = 0.0f;
    float h = 0.0f;
    if (!view || view->sink_top <= 0 || !content_box(obj, c, w, h)) {
        return;
    }
    const float top_tenths = static_cast<float>(std::max(view->sink_top, view->span_high));
    const float scale = h * (1.0f - kHeadroom) / top_tenths; // px per tenth
    const float bottom = static_cast<float>(c.y2);
    const float cx = static_cast<float>(c.x1) + w / 2.0f;
    auto y = [&](int t) { return bottom - static_cast<float>(t) * scale; };

    const lv_color_t metal = theme_manager_get_color("text_muted");
    const lv_color_t heat = theme_manager_get_color("warning");
    const lv_color_t fin = theme_manager_get_color("text_subtle");
    const lv_color_t band = theme_manager_get_color("primary");
    const lv_color_t path = theme_manager_get_color("text");

    // Heatsink with fins.
    const float sink_half = w * 0.36f;
    fill_rect(layer, cx - sink_half * 0.35f, y(view->sink_top), cx + sink_half * 0.35f,
              y(view->sink_bottom), metal, LV_OPA_COVER);
    const int fin_pitch = 25;
    for (int t = view->sink_bottom + 10; t < view->sink_top - 5; t += fin_pitch) {
        fill_rect(layer, cx - sink_half, y(t + 12), cx + sink_half, y(t), fin, LV_OPA_COVER, 2);
    }
    // Neck, between the block and the heatsink.
    const float neck_half = w * 0.07f;
    fill_rect(layer, cx - neck_half, y(view->sink_bottom), cx + neck_half, y(view->block), metal,
              LV_OPA_COVER);
    // Heater block and nozzle.
    const float block_half = w * 0.4f;
    const int block_bottom = std::min(kNozzleTenths, view->block / 2);
    fill_rect(layer, cx - block_half, y(view->block), cx + block_half, y(block_bottom), heat,
              LV_OPA_COVER, 2);
    const float nozzle_half = w * 0.15f;
    fill_tri(layer, pt(cx - nozzle_half, y(block_bottom)), pt(cx + nozzle_half, y(block_bottom)),
             pt(cx, bottom), metal);

    // The band the cooling strokes run in, across the whole drawing.
    if (view->span_high > view->span_low) {
        fill_rect(layer, static_cast<float>(c.x1), y(view->span_high), static_cast<float>(c.x2),
                  y(view->span_low), band, LV_OPA_40);
        stroke(layer, pt(static_cast<float>(c.x1), y(view->span_high)),
               pt(static_cast<float>(c.x2), y(view->span_high)), band, 2);
        stroke(layer, pt(static_cast<float>(c.x1), y(view->span_low)),
               pt(static_cast<float>(c.x2), y(view->span_low)), band, 2);
    }
    // The filament path down the middle.
    stroke(layer, pt(cx, y(view->sink_top) - h * kHeadroom * 0.8f), pt(cx, y(block_bottom)), path,
           2, LV_OPA_60);
}

void side_view_delete(lv_event_t* e) {
    auto* obj = lv_event_get_current_target_obj(e);
    delete static_cast<SideView*>(lv_obj_get_user_data(obj));
    lv_obj_set_user_data(obj, nullptr);
}

void* side_view_create(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    auto* parent = static_cast<lv_obj_t*>(lv_xml_state_get_parent(state));
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_user_data(obj, new SideView());
    lv_obj_add_event_cb(obj, draw_side_view, LV_EVENT_DRAW_MAIN_END, nullptr);
    lv_obj_add_event_cb(obj, side_view_delete, LV_EVENT_DELETE, nullptr);
    return obj;
}

template <int SideView::*Field> void side_view_observer(lv_observer_t* observer, lv_subject_t* s) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    if (auto* view = static_cast<SideView*>(lv_obj_get_user_data(obj))) {
        view->*Field = lv_subject_get_int(s);
        lv_obj_invalidate(obj);
    }
}

void side_view_apply(lv_xml_parser_state_t* state, const char** attrs) {
    auto* obj = static_cast<lv_obj_t*>(lv_xml_state_get_item(state));
    lv_xml_obj_apply(state, attrs);
    for (int i = 0; attrs[i] != nullptr; i += 2) {
        const char* name = attrs[i];
        lv_observer_cb_t cb = nullptr;
        if (std::strcmp(name, "bind_block") == 0) {
            cb = side_view_observer<&SideView::block>;
        } else if (std::strcmp(name, "bind_sink_bottom") == 0) {
            cb = side_view_observer<&SideView::sink_bottom>;
        } else if (std::strcmp(name, "bind_sink_top") == 0) {
            cb = side_view_observer<&SideView::sink_top>;
        } else if (std::strcmp(name, "bind_span_low") == 0) {
            cb = side_view_observer<&SideView::span_low>;
        } else if (std::strcmp(name, "bind_span_high") == 0) {
            cb = side_view_observer<&SideView::span_high>;
        } else {
            continue;
        }
        if (lv_subject_t* subject = lv_xml_get_subject(nullptr, attrs[i + 1])) {
            lv_subject_add_observer_obj(subject, cb, obj, nullptr);
        } else {
            spdlog::warn("[HotendSideView] Subject '{}' not found for {}", attrs[i + 1], name);
        }
    }
}

} // namespace

void register_tip_forming_sketch_widgets() {
    lv_xml_register_widget("tip_shape_sketch", tip_create, tip_apply);
    lv_xml_register_widget("hotend_side_view", side_view_create, side_view_apply);
    spdlog::trace("[TipFormingSketch] Widgets registered with XML system");
}

} // namespace helix::ui
