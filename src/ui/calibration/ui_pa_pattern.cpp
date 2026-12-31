// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_pa_pattern.h"

#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "theme_manager.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string_view>

namespace helix::ui {

namespace {

struct PatternState {
    std::vector<std::string> numbers;
    int picked = -1;
    int tapped = -1;
};

PatternState* state_of(lv_obj_t* obj) {
    return obj ? static_cast<PatternState*>(lv_obj_get_user_data(obj)) : nullptr;
}

void draw_line(lv_layer_t* layer, float x1, float y1, float x2, float y2, lv_color_t color,
               int32_t width, lv_opa_t opa = LV_OPA_COVER) {
    lv_draw_line_dsc_t d;
    lv_draw_line_dsc_init(&d);
    d.color = color;
    d.width = width;
    d.opa = opa;
    d.round_start = 1;
    d.round_end = 1;
    d.p1 = {static_cast<lv_value_precise_t>(x1), static_cast<lv_value_precise_t>(y1)};
    d.p2 = {static_cast<lv_value_precise_t>(x2), static_cast<lv_value_precise_t>(y2)};
    lv_draw_line(layer, &d);
}

/// Where the Vs go: their feet on the top and bottom line, their tips to the right.
struct Layout {
    float left = 0.0f; ///< the first V's feet
    float step = 0.0f;
    float reach = 0.0f; ///< from a V's feet to its tip
    float top = 0.0f;
    float bottom = 0.0f;
    float text_y = 0.0f;
    const lv_font_t* font = nullptr;

    [[nodiscard]] float middle() const {
        return (top + bottom) / 2.0f;
    }
};

Layout measure(lv_obj_t* obj, size_t count) {
    lv_area_t box;
    lv_obj_get_content_coords(obj, &box);
    Layout l;
    l.font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
    const auto text_h = static_cast<float>(lv_font_get_line_height(l.font));
    const auto width = static_cast<float>(lv_area_get_width(&box));
    l.top = static_cast<float>(box.y1) + 3.0f;
    l.bottom = static_cast<float>(box.y2) - text_h - 4.0f;
    l.text_y = l.bottom + 4.0f;
    // The first and last number stand out beside their Vs by half their width.
    const float side = text_h;
    l.reach = std::min((l.bottom - l.top) / 2.0f, width * 0.25f);
    l.left = static_cast<float>(box.x1) + side;
    const float across = width - side - std::max(side, l.reach + 4.0f);
    l.step = count > 1 ? across / static_cast<float>(count - 1) : 0.0f;
    return l;
}

void draw_v(lv_layer_t* layer, const Layout& l, size_t i, lv_color_t color, int32_t width) {
    const float foot = l.left + static_cast<float>(i) * l.step;
    draw_line(layer, foot, l.top, foot + l.reach, l.middle(), color, width);
    draw_line(layer, foot, l.bottom, foot + l.reach, l.middle(), color, width);
}

void on_draw_pattern(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_current_target_obj(e);
    const PatternState* st = state_of(obj);
    lv_layer_t* layer = lv_event_get_layer(e);
    if (!st || !layer || st->numbers.empty()) {
        return;
    }
    const Layout l = measure(obj, st->numbers.size());
    if (l.bottom - l.top < 12.0f) {
        return;
    }
    const lv_color_t plain = theme_manager_get_color("text_muted");
    const lv_color_t chosen = theme_manager_get_color("primary");
    const auto width = std::clamp(static_cast<int32_t>(l.step * 0.3f), int32_t{2}, int32_t{6});
    const auto picked = static_cast<size_t>(std::max(0, st->picked));
    for (size_t i = 0; i < st->numbers.size(); ++i) {
        if (st->picked < 0 || i != picked) {
            draw_v(layer, l, i, plain, width);
        }
        if (st->numbers[i].empty()) {
            continue;
        }
        lv_draw_label_dsc_t d;
        lv_draw_label_dsc_init(&d);
        d.base.obj = obj;
        d.text = st->numbers[i].c_str();
        d.text_local = 1;
        d.color = theme_manager_get_color("text");
        d.font = l.font;
        d.align = LV_TEXT_ALIGN_CENTER;
        const auto x = static_cast<int32_t>(l.left + static_cast<float>(i) * l.step);
        const auto y = static_cast<int32_t>(l.text_y);
        const int32_t half = lv_font_get_line_height(l.font) * 2;
        const lv_area_t area{x - half, y, x + half, y + lv_font_get_line_height(l.font)};
        lv_draw_label(layer, &d, &area);
    }
    // Last, so its neighbors do not cover it.
    if (st->picked >= 0 && picked < st->numbers.size()) {
        draw_v(layer, l, picked, chosen, width + 3);
    }
}

void on_press(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_current_target_obj(e);
    lv_indev_t* indev = lv_indev_active();
    PatternState* st = state_of(obj);
    if (!indev || !st || st->numbers.empty()) {
        return;
    }
    const Layout l = measure(obj, st->numbers.size());
    if (l.step <= 0.0f || l.bottom <= l.top) {
        return;
    }
    lv_point_t p;
    lv_indev_get_point(indev, &p);
    // Along the V's own slope, so a tap on any part of it is on that V.
    const float half = (l.bottom - l.top) / 2.0f;
    const float away = std::min(1.0f, std::fabs(static_cast<float>(p.y) - l.middle()) / half);
    const float foot = static_cast<float>(p.x) - l.reach * (1.0f - away);
    const int v = std::clamp(static_cast<int>(std::lround((foot - l.left) / l.step)), 0,
                             static_cast<int>(st->numbers.size()) - 1);
    if (lv_event_get_code(e) == LV_EVENT_PRESSING && v == st->tapped) {
        return;
    }
    st->tapped = v;
    lv_obj_send_event(obj, LV_EVENT_VALUE_CHANGED, nullptr);
}

void on_delete_pattern(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_current_target_obj(e);
    delete state_of(obj);
    lv_obj_set_user_data(obj, nullptr);
}

lv_obj_t* create_plain(lv_xml_parser_state_t* state) {
    auto* obj = lv_obj_create(static_cast<lv_obj_t*>(lv_xml_state_get_parent(state)));
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    return obj;
}

void* create_pattern(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    lv_obj_t* obj = create_plain(state);
    lv_obj_set_user_data(obj, new PatternState{});
    lv_obj_add_event_cb(obj, on_draw_pattern, LV_EVENT_DRAW_MAIN_END, nullptr);
    // A drag picks along the row; it never scrolls or swipes the page.
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_SCROLL_CHAIN);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_GESTURE_BUBBLE);
    for (const lv_event_code_t code : {LV_EVENT_PRESSED, LV_EVENT_PRESSING}) {
        lv_obj_add_event_cb(obj, on_press, code, nullptr);
    }
    lv_obj_add_event_cb(obj, on_delete_pattern, LV_EVENT_DELETE, nullptr);
    return obj;
}

// The close-ups

enum Look : intptr_t { kLow = 0, kGood = 1, kHigh = 2 };

/// Two walls of a V around its tip, as the test prints them.
void on_draw_tip(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_current_target_obj(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    if (!layer) {
        return;
    }
    const auto look = static_cast<Look>(reinterpret_cast<intptr_t>(lv_obj_get_user_data(obj)));
    lv_area_t box;
    lv_obj_get_content_coords(obj, &box);
    const auto size =
        static_cast<float>(std::min(lv_area_get_width(&box), lv_area_get_height(&box)));
    const lv_color_t plastic = theme_manager_get_color("text_muted");
    const auto width = std::max<int32_t>(3, static_cast<int32_t>(std::lround(size / 7.0f)));
    const auto wall = static_cast<float>(width);
    const float mid = static_cast<float>(box.y1 + box.y2) / 2.0f;
    const float reach = (size - wall) / 2.0f;
    const float apart = wall * 1.41f + 2.0f;
    const float front = static_cast<float>(box.x1) + wall / 2.0f + reach + apart;
    // Too much pressure advance starves the walls on their way into the tip.
    const float gap = look == kHigh ? wall * 1.7f : 0.0f;
    for (const float tip : {front - apart, front}) {
        for (const float side : {-1.0f, 1.0f}) {
            draw_line(layer, tip - reach, mid + side * reach, tip - gap, mid + side * gap, plastic,
                      width);
        }
    }
    const auto dot = [&](float x, float radius) {
        const auto r = static_cast<int32_t>(std::lround(radius));
        const auto cx = static_cast<int32_t>(std::lround(x));
        const auto cy = static_cast<int32_t>(std::lround(mid));
        lv_draw_rect_dsc_t d;
        lv_draw_rect_dsc_init(&d);
        d.bg_color = plastic;
        d.radius = LV_RADIUS_CIRCLE;
        const lv_area_t a{cx - r, cy - r, cx + r, cy + r};
        lv_draw_rect(layer, &d, &a);
    };
    if (look == kHigh) {
        dot(front, wall * 0.45f);
    } else if (look == kLow) {
        // Too little lets the plastic pile up on it.
        dot(front - wall * 0.2f, wall * 1.35f);
    }
}

void* create_tip(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    lv_obj_t* obj = create_plain(state);
    lv_obj_remove_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(obj, on_draw_tip, LV_EVENT_DRAW_MAIN_END, nullptr);
    return obj;
}

void apply_tip(lv_xml_parser_state_t* state, const char** attrs) {
    lv_xml_obj_apply(state, attrs);
    auto* obj = static_cast<lv_obj_t*>(lv_xml_state_get_item(state));
    if (const char* look = lv_xml_get_value_of(attrs, "look")) {
        const std::string_view name(look);
        const Look value = name == "low" ? kLow : name == "high" ? kHigh : kGood;
        lv_obj_set_user_data(obj, reinterpret_cast<void*>(static_cast<intptr_t>(value)));
    }
}

} // namespace

void register_pa_pattern_widgets() {
    lv_xml_register_widget("pa_pattern", create_pattern, lv_xml_obj_apply);
    lv_xml_register_widget("pa_tip", create_tip, apply_tip);
}

void pa_pattern_set(lv_obj_t* pattern, const std::vector<std::string>& numbers, int picked) {
    PatternState* st = state_of(pattern);
    if (!st || (st->numbers == numbers && st->picked == picked)) {
        return;
    }
    st->numbers = numbers;
    st->picked = picked;
    lv_obj_invalidate(pattern);
}

int pa_pattern_tapped(lv_obj_t* pattern) {
    const PatternState* st = state_of(pattern);
    return st ? st->tapped : -1;
}

} // namespace helix::ui
