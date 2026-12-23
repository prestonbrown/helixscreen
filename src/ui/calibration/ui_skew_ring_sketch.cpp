// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_skew_ring_sketch.h"

#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "illustration_kit.h"
#include "skew_ring.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace helix::ui {

namespace {

namespace art = illustration;

// The printed ring's own measures, mm (scripts/gen_skew_ring_toolpaths.py slices the
// same shape): the wall, the stop tabs beside each slot, and what the beam rests on: tall
// posts for an outside reading, low bars in the bore for an inside one.
constexpr float kWallMm = static_cast<float>(skew_ring::kWallsMm) / 2.0f;
constexpr float kSlotHalf = 2.0f;
constexpr float kTabOuter = 6.0f; ///< from the measuring line to a tab's far edge
constexpr float kTabReach = static_cast<float>(skew_ring::kTabsMm) / 2.0f;
constexpr float kTabGap = 1.2f;
constexpr float kPostWidth = 5.0f;
constexpr float kPostInset = 1.4f;
constexpr float kBarGap = 9.5f; ///< from the inner face to the bar; the tabs reach it
constexpr float kBarDepth = 4.0f;
/// The outside measuring line is this far to one side of the ring's center, the inside one
/// to the other side.
constexpr float kOutsideLine = 12.0f;
constexpr float kInsideLine = 6.3f;
constexpr float kInsideLineSmall = 2.2f; ///< the bars of the 92 mm ring would meet otherwise
constexpr int kSmallRingMm = 100;        ///< rings under this are laid out as small
/// The letters and dots stand on the full-height strip along the inner edge, between these.
constexpr float kStripMid = 4.0f;
constexpr float kMarksFar = 17.0f;
constexpr float kMarksFarSmall = 13.0f;
constexpr float kMarksNear = 7.6f;
/// How far the jaws stick out past the face they rest on.
constexpr float kJawMm = 9.0f;
constexpr float kDegreesPerFace = 45.0f;
constexpr float kPi = 3.14159265f;

struct Sketch {
    int ring_mm = skew_ring::kRingSizesMm[0];
    int direction = -1;
    int side = 0;
};

Sketch* sketch_of(void* obj) {
    return static_cast<Sketch*>(lv_obj_get_user_data(static_cast<lv_obj_t*>(obj)));
}

/// The ring's frame: mm from its center, x to the right and y to the back.
struct Frame {
    float cx = 0.0f;
    float cy = 0.0f;
    float scale = 1.0f;

    /// The point @p out from the center along the face at @p degrees, and @p along it.
    art::Pt at(float degrees, float out, float along) const {
        const float a = degrees * kPi / 180.0f;
        const float x = out * std::cos(a) - along * std::sin(a);
        const float y = out * std::sin(a) + along * std::cos(a);
        return {cx + x * scale, cy - y * scale};
    }
};

void quad(lv_layer_t* layer, art::Pt a, art::Pt b, art::Pt c, art::Pt d, lv_color_t color,
          lv_opa_t opa = LV_OPA_COVER) {
    art::fill_triangle(layer, a, b, c, color, opa);
    art::fill_triangle(layer, a, c, d, color, opa);
    if (opa == LV_OPA_COVER) {
        // The two triangles' antialiased edges leave a seam along the diagonal.
        art::stroke(layer, a, c, color, 1);
    }
}

/// A rectangle in a face's own axes.
void face_rect(lv_layer_t* layer, const Frame& f, float degrees, float out0, float out1,
               float along0, float along1, lv_color_t color, lv_opa_t opa = LV_OPA_COVER) {
    quad(layer, f.at(degrees, out0, along0), f.at(degrees, out1, along0),
         f.at(degrees, out1, along1), f.at(degrees, out0, along1), color, opa);
}

void on_draw(lv_event_t* e) {
    auto* obj = lv_event_get_current_target_obj(e);
    const Sketch* s = sketch_of(obj);
    lv_layer_t* layer = lv_event_get_layer(e);
    lv_area_t c;
    lv_obj_get_content_coords(obj, &c);
    const auto w = static_cast<float>(lv_area_get_width(&c));
    const auto h = static_cast<float>(lv_area_get_height(&c));
    if (!s || w < 60.0f || h < 60.0f) {
        return;
    }
    const float outer = static_cast<float>(s->ring_mm) / 2.0f;
    const float inner = outer - kWallMm;
    Frame f;
    f.cx = static_cast<float>(c.x1) + w / 2.0f;
    f.cy = static_cast<float>(c.y1) + h / 2.0f;
    f.scale = (std::min(w, h) / 2.0f - 2.0f) / (outer + kJawMm);

    const lv_color_t plastic = theme_manager_get_color("elevated_bg");
    const lv_color_t edge = theme_manager_get_color("text_muted");
    // Between the ring and its tabs, so the posts and bars read as raised.
    const lv_color_t rest = lv_color_mix(edge, plastic, LV_OPA_40);
    const lv_color_t ink = theme_manager_get_color("text");
    const lv_color_t lit = theme_manager_get_color("primary");
    const lv_color_t tool = theme_manager_get_color("warning");

    const bool measuring = s->direction >= 0;
    const bool outside = s->side == static_cast<int>(skew_ring::Side::Outside);
    const float lit_degrees = static_cast<float>(s->direction) * kDegreesPerFace;
    const bool small = s->ring_mm < kSmallRingMm;
    const float inside_line = small ? kInsideLineSmall : kInsideLine;

    // Half a face's width at a distance from the center: the octagon's corner.
    const float corner = std::tan(kPi / 8.0f);
    for (int k = 0; k < 8; ++k) {
        const float a = static_cast<float>(k) * kDegreesPerFace;
        quad(layer, f.at(a, outer, -outer * corner), f.at(a, outer, outer * corner),
             f.at(a, inner, inner * corner), f.at(a, inner, -inner * corner), plastic);
        // Covers the seam where this face's antialiased end meets the next one's.
        art::stroke(layer, f.at(a, outer, outer * corner), f.at(a, inner, inner * corner), plastic,
                    2);
        art::stroke(layer, f.at(a, outer, -outer * corner), f.at(a, outer, outer * corner), edge,
                    1);
        art::stroke(layer, f.at(a, inner, -inner * corner), f.at(a, inner, inner * corner), edge,
                    1);
    }

    for (int k = 0; k < 8; ++k) {
        const float a = static_cast<float>(k) * kDegreesPerFace;
        const bool this_direction = measuring && (k % 4) == s->direction;
        const lv_color_t out_tabs = this_direction && outside ? lit : edge;
        const lv_color_t in_tabs = this_direction && !outside ? lit : edge;
        // A measuring line runs straight across, so it is on the other hand at its far end.
        const float hand = k < 4 ? 1.0f : -1.0f;
        const float out_line = hand * kOutsideLine;
        const float in_line = -hand * inside_line;
        const float bar = inner - kBarGap;
        for (const float m : {-1.0f, 1.0f}) {
            face_rect(layer, f, a, outer, outer + kTabReach, out_line + m * (kSlotHalf + kTabGap),
                      out_line + m * kTabOuter, out_tabs);
            face_rect(layer, f, a, outer + kTabGap, outer + kTabReach, out_line + m * kSlotHalf,
                      out_line + m * (kSlotHalf + kTabGap), out_tabs);
            face_rect(layer, f, a, bar, inner, in_line + m * (kSlotHalf + kTabGap),
                      in_line + m * kTabOuter, in_tabs);
            face_rect(layer, f, a, bar, inner - kTabGap, in_line + m * kSlotHalf,
                      in_line + m * (kSlotHalf + kTabGap), in_tabs);
        }
        face_rect(layer, f, a, inner + kPostInset, outer - kPostInset, out_line - kPostWidth / 2.0f,
                  out_line + kPostWidth / 2.0f, this_direction && outside ? lit : rest);
        face_rect(layer, f, a, bar - kBarDepth, bar, in_line - kTabOuter, in_line + kTabOuter,
                  this_direction && !outside ? lit : rest);
    }

    // The letters and dots, beside each face's post.
    const lv_font_t* font = theme_manager_get_font("font_small");
    const float strip = inner + kStripMid;
    const float marks_far = small ? kMarksFarSmall : kMarksFar;
    const float fit = std::min(1.0f, (kMarksNear + marks_far) / 23.0f);
    struct Mark {
        const char* letter;
        int dots;
        int face;
    };
    static constexpr Mark kMarks[] = {{"R", 1, 0}, {"", 2, 1}, {"B", 3, 2}, {"", 4, 3},
                                      {"L", 1, 4}, {"", 2, 5}, {"F", 3, 6}, {"", 4, 7}};
    for (const Mark& mark : kMarks) {
        const float a = static_cast<float>(mark.face) * kDegreesPerFace;
        const float hand = mark.face < 4 ? 1.0f : -1.0f;
        if (mark.letter[0] != '\0') {
            art::text_centered(layer, mark.letter, f.at(a, strip, hand * (2.7f * fit - marks_far)),
                               font, ink);
        }
        const float middle = hand * (10.2f * fit - marks_far);
        const float pitch = 3.0f * fit;
        for (int i = 0; i < mark.dots; ++i) {
            // Four stand in a square, fewer in a row.
            const bool square = mark.dots == 4;
            const float out = square ? (static_cast<float>(i / 2) - 0.5f) * pitch : 0.0f;
            const float along =
                square ? (static_cast<float>(i % 2) - 0.5f) * pitch
                       : (static_cast<float>(i) - static_cast<float>(mark.dots - 1) / 2.0f) * pitch;
            art::fill_circle(layer, f.at(a, strip + out, middle + along),
                             std::max(1.5f, 1.1f * fit * f.scale), ink);
        }
    }

    if (!measuring) {
        return;
    }
    // The caliper: its beam lies on the posts or the bars, a jaw in each slot, on the
    // outside faces or against the inside ones.
    const float face = outside ? outer : inner;
    const float reach = outside ? kJawMm : -kJawMm;
    const float line = outside ? kOutsideLine : -inside_line;
    face_rect(layer, f, lit_degrees, -face, face, line - kSlotHalf * 0.85f,
              line + kSlotHalf * 0.85f, tool, LV_OPA_40);
    face_rect(layer, f, lit_degrees, face, face + reach, line - kSlotHalf, line + kSlotHalf, tool);
    face_rect(layer, f, lit_degrees + 180.0f, face, face + reach, -line - kSlotHalf,
              -line + kSlotHalf, tool);
}

void on_delete(lv_event_t* e) {
    auto* obj = lv_event_get_current_target_obj(e);
    delete sketch_of(obj);
    lv_obj_set_user_data(obj, nullptr);
}

template <int Sketch::*Member> void value_observer(lv_observer_t* observer, lv_subject_t* subject) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(observer));
    if (Sketch* s = sketch_of(obj)) {
        s->*Member = lv_subject_get_int(subject);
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
        if (std::strcmp(name, "bind_mm") == 0) {
            cb = value_observer<&Sketch::ring_mm>;
        } else if (std::strcmp(name, "bind_direction") == 0) {
            cb = value_observer<&Sketch::direction>;
        } else if (std::strcmp(name, "bind_side") == 0) {
            cb = value_observer<&Sketch::side>;
        } else {
            continue;
        }
        if (lv_subject_t* subject = lv_xml_get_subject(nullptr, attrs[i + 1])) {
            lv_subject_add_observer_obj(subject, cb, obj, nullptr);
        } else {
            spdlog::warn("[SkewRingSketch] Subject '{}' not found for {}", attrs[i + 1], name);
        }
    }
}

} // namespace

void register_skew_ring_sketch_widget() {
    lv_xml_register_widget("skew_ring_sketch", sketch_create, sketch_apply);
    spdlog::trace("[SkewRingSketch] Widget registered with XML system");
}

} // namespace helix::ui
