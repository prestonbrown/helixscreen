// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_rotation_distance_sketch.h"

#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "illustration_kit.h"
#include "rotation_distance_flow.h"
#include "theme_manager.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <string>

namespace helix::ui {

namespace {

namespace art = illustration;
using rotation_distance::Stage;

constexpr uint32_t kCaliperLoopMs = 4500;
/// How long the strand takes to reach a new bind_fed value, which arrives once a second.
constexpr uint32_t kFedGlideMs = 1000;
/// The strand moves a pixel or two a second while Klipper extrudes on the same CPU, so the
/// drawing is repainted by the distance moved and not by the frame.
constexpr float kRepaintPx = 0.5f;

struct Sketch {
    int stage = 0;
    int mark = 0;     ///< tenths of a mm, 0 for none typed
    float fed = 0.0f; ///< tenths of a mm
    float painted_fed = 0.0f;
    float px_per_tenth = 0.0f; ///< the drawing's scale, 0 before it is first drawn
    int asked = 0;             ///< tenths of a mm
    float opening = 1.0f;
    std::string readout;
    std::string target;
};

Sketch* sketch_of(void* obj) {
    return static_cast<Sketch*>(lv_obj_get_user_data(static_cast<lv_obj_t*>(obj)));
}

void on_draw(lv_event_t* e) {
    auto* obj = lv_event_get_current_target_obj(e);
    Sketch* s = sketch_of(obj);
    lv_layer_t* layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_content_coords(obj, &c);
    const auto w = static_cast<float>(lv_area_get_width(&c));
    const auto h = static_cast<float>(lv_area_get_height(&c));
    if (!s || w < 40.0f || h < 80.0f) {
        return;
    }
    const lv_font_t* font = theme_manager_get_font("font_small");
    const auto x0 = static_cast<float>(c.x1);
    const auto y0 = static_cast<float>(c.y1);
    const auto stage = static_cast<Stage>(s->stage);
    const bool feeding = stage == Stage::Extruding;
    const bool after = stage == Stage::Measure;
    const bool result = stage == Stage::Result;

    const lv_color_t strand = theme_manager_get_color("warning");
    const lv_color_t mark_color = theme_manager_get_color("primary");
    const lv_color_t body = theme_manager_get_color("elevated_bg");
    const lv_color_t edge = theme_manager_get_color("border");

    const float cx = x0 + w * 0.37f;
    const float strand_w = std::max(6.0f, w * 0.035f);
    const float tube_w = strand_w * 2.2f;
    const float display_h = art::caliper_display_height(font);
    const float top = y0 + display_h + 6.0f; // the mark before extruding
    const float rim = y0 + h * 0.66f;
    const float block_top = y0 + h * 0.78f;
    const float block_bottom = y0 + h * 0.93f;

    const float mark_tenths = s->mark > 0
                                  ? static_cast<float>(s->mark)
                                  : static_cast<float>(rotation_distance::kSuggestedMarkMm) * 10.0f;
    const float px_per_tenth = (rim - top) / mark_tenths;
    s->px_per_tenth = px_per_tenth;
    const float moved = s->fed * px_per_tenth;
    // Where the mark is, and on the result where it should have stopped. The gap between them is
    // a few pixels at scale, so it is drawn at least a line of text tall.
    float mark_y = std::max(top, top + moved);
    float target_y = top + static_cast<float>(s->asked) * px_per_tenth;
    if (result) {
        const float gap = std::max(std::fabs(target_y - mark_y),
                                   static_cast<float>(lv_font_get_line_height(font)));
        const bool short_feed = mark_y < target_y;
        const float lower = std::min(std::max(mark_y, target_y), rim - 4.0f);
        mark_y = short_feed ? lower - gap : lower;
        target_y = short_feed ? lower : lower - gap;
    }

    // The strand, through the tube and into the extruder.
    art::filament(layer, cx, y0, block_top + 2.0f, strand_w, 14.0f, moved, strand);
    art::ptfe_tube(layer, cx, rim, block_top, tube_w);

    // The extruder, its drive gears turning with the strand, and the nozzle.
    const float block_half = std::min(w * 0.24f, (block_bottom - block_top) * 1.1f);
    art::fill_rect(layer, cx - block_half, block_top, cx + block_half, block_bottom, body,
                   LV_OPA_COVER, 6.0f);
    art::outline_rect(layer, cx - block_half, block_top, cx + block_half, block_bottom, edge, 1,
                      6.0f);
    const float gear_r = (block_bottom - block_top) * 0.32f;
    const float gear_y = (block_top + block_bottom) / 2.0f;
    art::fill_rect(layer, cx - strand_w / 2.0f, block_top, cx + strand_w / 2.0f, block_bottom,
                   strand);
    const lv_color_t gear = theme_manager_get_color("text_muted");
    for (const float side : {-1.0f, 1.0f}) {
        const art::Pt hub{cx + side * (gear_r + strand_w * 0.4f), gear_y};
        art::fill_circle(layer, hub, gear_r, gear);
        // Both turn so that the side at the strand moves down.
        const float angle = side * moved / gear_r;
        for (int i = 0; i < 3; ++i) {
            const float a = angle + static_cast<float>(i) * 1.0472f;
            const float dx = std::cos(a) * gear_r * 0.8f;
            const float dy = -std::sin(a) * gear_r * 0.8f;
            art::stroke(layer, {hub.x - dx, hub.y - dy}, {hub.x + dx, hub.y + dy}, body, 2);
        }
    }
    const float nozzle_half = block_half * 0.35f;
    art::fill_triangle(layer, {cx - nozzle_half, block_bottom}, {cx + nozzle_half, block_bottom},
                       {cx, y0 + h}, gear);

    // The mark, and where it was before extruding.
    const float mark_half = strand_w * 1.2f;
    if (feeding || after || result) {
        const std::string was = fmt::format("{:.0f} mm", mark_tenths / 10.0f);
        art::stroke(layer, {cx - tube_w, top}, {cx + tube_w, top}, mark_color, 2, LV_OPA_50, 4);
        art::text_centered(layer, was.c_str(), {x0 + (cx - tube_w * 1.2f - x0) / 2.0f, top}, font,
                           theme_manager_get_color("text_muted"));
        const float head = tube_w * 0.45f;
        const float ax = cx - tube_w * 1.1f;
        if (mark_y - top > head * 3.0f) {
            art::stroke(layer, {ax, top + 6.0f}, {ax, mark_y - head}, mark_color, 2);
            art::fill_triangle(layer, {ax - head * 0.7f, mark_y - head},
                               {ax + head * 0.7f, mark_y - head}, {ax, mark_y}, mark_color);
        }
    }
    if (result) {
        const float x1 = cx + mark_half;
        const float x2 = x0 + w;
        const lv_color_t off = theme_manager_get_color("danger");
        art::fill_rect(layer, cx - tube_w, std::min(mark_y, target_y), x2,
                       std::max(mark_y, target_y), off, LV_OPA_30);
        art::stroke(layer, {cx - tube_w, target_y}, {x2, target_y}, off, 2, LV_OPA_COVER, 4);
        art::stroke(layer, {x1, mark_y}, {x2, mark_y}, mark_color, 2);
        // Each label sits outside the band, on its own line's side.
        const float up = static_cast<float>(lv_font_get_line_height(font)) * 0.65f;
        const float sign = mark_y < target_y ? 1.0f : -1.0f;
        const float mid = (x1 + x2) / 2.0f;
        art::text_centered(layer, s->readout.c_str(), {mid, mark_y - sign * up}, font,
                           theme_manager_get_color("text"));
        art::text_centered(layer, s->target.c_str(), {mid, target_y + sign * up}, font,
                           theme_manager_get_color("text_muted"));
    }
    art::fill_rect(layer, cx - mark_half, mark_y - 2.0f, cx + mark_half, mark_y + 3.0f, mark_color);

    if (stage == Stage::Mark || after) {
        art::Caliper cal;
        cal.tip_x = cx + strand_w * 0.7f;
        cal.beam_x = x0 + w * 0.56f;
        cal.right_x = x0 + w - 2.0f;
        cal.zero_y = rim;
        cal.jaw_y = rim - (rim - mark_y) * s->opening;
        cal.top_y = y0;
        cal.readout = s->readout.c_str();
        art::caliper(layer, cal, font);
    }
}

void on_delete(lv_event_t* e) {
    auto* obj = lv_event_get_current_target_obj(e);
    lv_anim_delete(obj, nullptr);
    delete sketch_of(obj);
    lv_obj_set_user_data(obj, nullptr);
}

void opening_exec(void* obj, int32_t t_ms) {
    if (Sketch* s = sketch_of(obj)) {
        const float opening = art::open_hold_close(static_cast<uint32_t>(t_ms), kCaliperLoopMs);
        if (opening != s->opening) { // held for most of the loop: nothing to repaint
            s->opening = opening;
            lv_obj_invalidate(static_cast<lv_obj_t*>(obj));
        }
    }
}

void fed_exec(void* obj, int32_t hundredths) {
    if (Sketch* s = sketch_of(obj)) {
        s->fed = static_cast<float>(hundredths) / 10.0f;
        const float moved_px = std::fabs(s->fed - s->painted_fed) * s->px_per_tenth;
        if (moved_px >= kRepaintPx || s->px_per_tenth <= 0.0f) {
            s->painted_fed = s->fed;
            lv_obj_invalidate(static_cast<lv_obj_t*>(obj));
        }
    }
}

bool animated() {
    return DisplaySettingsManager::instance().get_animations_enabled();
}

void start_anim(lv_obj_t* obj, lv_anim_exec_xcb_t exec, int32_t from, int32_t to, uint32_t ms,
                uint32_t repeat) {
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, obj);
    lv_anim_set_values(&a, from, to);
    lv_anim_set_duration(&a, ms);
    lv_anim_set_repeat_count(&a, repeat);
    lv_anim_set_path_cb(&a, lv_anim_path_linear);
    lv_anim_set_exec_cb(&a, exec);
    lv_anim_start(&a);
}

void stage_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    Sketch* s = sketch_of(obj);
    const int stage = lv_subject_get_int(subject);
    if (!s || stage == s->stage) {
        return;
    }
    s->stage = stage;
    lv_anim_delete(obj, opening_exec);
    s->opening = 1.0f;
    const auto now = static_cast<Stage>(stage);
    if ((now == Stage::Mark || now == Stage::Measure) && animated()) {
        start_anim(obj, opening_exec, 0, static_cast<int32_t>(kCaliperLoopMs), kCaliperLoopMs,
                   LV_ANIM_REPEAT_INFINITE);
    }
    lv_obj_invalidate(obj);
}

void mark_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    if (Sketch* s = sketch_of(obj)) {
        s->mark = lv_subject_get_int(subject);
        lv_obj_invalidate(obj);
    }
}

void fed_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    Sketch* s = sketch_of(obj);
    if (!s) {
        return;
    }
    const auto from = static_cast<int32_t>(std::lround(s->fed * 10.0f));
    const int32_t to = lv_subject_get_int(subject) * 10;
    lv_anim_delete(obj, fed_exec);
    // Forward only: a strand sliding back out would say the printer retracted it.
    if (to > from && animated()) {
        start_anim(obj, fed_exec, from, to, kFedGlideMs, 1);
    } else {
        fed_exec(obj, to);
    }
}

void asked_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    if (Sketch* s = sketch_of(obj)) {
        s->asked = lv_subject_get_int(subject);
        lv_obj_invalidate(obj);
    }
}

void target_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    if (Sketch* s = sketch_of(obj)) {
        s->target = lv_subject_get_string(subject);
        lv_obj_invalidate(obj);
    }
}

void readout_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    if (Sketch* s = sketch_of(obj)) {
        s->readout = lv_subject_get_string(subject);
        lv_obj_invalidate(obj);
    }
}

void* sketch_create(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    auto* parent = static_cast<lv_obj_t*>(lv_xml_state_get_parent(state));
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, false);
    lv_obj_set_user_data(obj, new Sketch());
    lv_obj_add_event_cb(obj, on_draw, LV_EVENT_DRAW_MAIN_END, nullptr);
    lv_obj_add_event_cb(obj, on_delete, LV_EVENT_DELETE, nullptr);
    return obj;
}

void sketch_apply(lv_xml_parser_state_t* state, const char** attrs) {
    auto* obj = static_cast<lv_obj_t*>(lv_xml_state_get_item(state));
    lv_xml_obj_apply(state, attrs);
    for (int i = 0; attrs[i] != nullptr; i += 2) {
        const char* name = attrs[i];
        lv_observer_cb_t cb = nullptr;
        if (std::strcmp(name, "bind_stage") == 0) {
            cb = stage_observer;
        } else if (std::strcmp(name, "bind_mark") == 0) {
            cb = mark_observer;
        } else if (std::strcmp(name, "bind_fed") == 0) {
            cb = fed_observer;
        } else if (std::strcmp(name, "bind_asked") == 0) {
            cb = asked_observer;
        } else if (std::strcmp(name, "bind_target") == 0) {
            cb = target_observer;
        } else if (std::strcmp(name, "bind_readout") == 0) {
            cb = readout_observer;
        } else {
            continue;
        }
        if (lv_subject_t* subject = lv_xml_get_subject(nullptr, attrs[i + 1])) {
            lv_subject_add_observer_obj(subject, cb, obj, nullptr);
        } else {
            spdlog::warn("[RotationDistanceSketch] Subject '{}' not found for {}", attrs[i + 1],
                         name);
        }
    }
}

} // namespace

void register_rotation_distance_sketch_widget() {
    lv_xml_register_widget("rotation_distance_sketch", sketch_create, sketch_apply);
    spdlog::trace("[RotationDistanceSketch] Widget registered with XML system");
}

} // namespace helix::ui
