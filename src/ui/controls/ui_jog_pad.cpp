// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_jog_pad.h"

#include "ui_fonts.h"
#include "ui_utils.h"
#include "ui_widget_memory.h"

#include "hold_repeat_timer.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstring>

using namespace helix;

// Mode distances are defined in ui_panel_motion.h via get_jog_mode_distances()

// Zone boundary ratios (as fraction of total radius)
// Home button: 0% - 25%
// Inner zone (1mm): 25% - 60%
// Outer zone (10mm): 60% - 100%
static constexpr float kHomeZoneRatio = 0.25f;
static constexpr float kInnerZoneBoundaryRatio = 0.60f; // Inner/outer zone boundary

// Responsive font selection using theme system
// Returns icon font for home button (radius-based for icon sizing)
static const lv_font_t* get_icon_font(int32_t radius) {
    if (radius >= 120)
        return helix::theme_scaled_face("mdi_icons_32", &mdi_icons_32);
    return helix::theme_scaled_face("mdi_icons_24", &mdi_icons_24); // Minimum readable size
}

// Axis labels (X+, Y-, etc) - use small font from theme
static const lv_font_t* get_label_font([[maybe_unused]] int32_t radius) {
    const lv_font_t* font = theme_manager_get_font("font_small");
    return font ? font : &noto_sans_14; // Fallback if theme not ready
}

// Distance labels (1mm, 10mm) - use extra small font from theme
static const lv_font_t* get_distance_font([[maybe_unused]] int32_t radius) {
    const lv_font_t* font = theme_manager_get_font("font_xs");
    return font ? font : &noto_sans_10; // Fallback if theme not ready
}

// Widget state (stored in LVGL object user_data)
typedef struct {
    // Callbacks
    jog_pad_jog_cb_t jog_callback;
    jog_pad_home_cb_t home_callback;
    void* jog_user_data;
    void* home_user_data;

    // Current jog mode
    JogMode current_mode;

    // Cached zone geometry in pixels (recomputed from radius each time geometry is known).
    // Single source of truth for the zone-boundary formulas — see jog_pad_recompute_zones().
    int32_t radius_px;
    int32_t home_radius_px;
    int32_t inner_boundary_px;

    // Press state tracking for visual feedback
    bool is_pressed;
    JogDirection pressed_direction;
    bool pressed_is_inner;
    bool pressed_is_home;

    // Hold-to-repeat: the ring distance captured at press time; each repeat
    // re-fires the zone under the press point until release, refusal or a
    // slide into another zone.
    helix::HoldRepeatTimer hold_timer;
    float hold_distance_mm;
    // Whether a repeat tick has already fired for this press: the first tick
    // is the press's initial jog, later ones are repeats.
    bool hold_repeated;

    // Homing state: when false (not all axes homed) the center home button is
    // drawn in a warning color to signal that homing is required.
    bool is_homed;

    helix::JogPadZoneOptions zone_options;

    // Theme-aware colors (loaded from component scope or fallbacks)
    lv_color_t jog_color_outer_ring;
    lv_color_t jog_color_inner_circle;
    lv_color_t jog_color_ground; ///< The surface behind the pad: the gaps between its rings
    lv_color_t jog_color_home_bg;
    lv_color_t jog_color_home_border;
    lv_color_t jog_color_home_text;
    lv_color_t jog_color_home_border_unhomed;
    lv_color_t jog_color_home_text_unhomed;
    lv_color_t jog_color_distance_labels;
    lv_color_t jog_color_inner_distance_label;
    lv_color_t jog_color_axis_labels;
    lv_color_t jog_color_highlight;
    lv_color_t jog_color_outline;
    bool outlined; ///< Rings drawn as lines over a faint fill
} jog_pad_state_t;

// Helper: Get widget state from object
static jog_pad_state_t* get_state(lv_obj_t* obj) {
    return (jog_pad_state_t*)lv_obj_get_user_data(obj);
}

// Helper: Recompute cached zone-boundary pixel values from the total radius.
// This is the SINGLE place the zone-ratio formulas live — draw, press, and click
// all call this before reading the cached fields, so the math can never drift.
static void jog_pad_recompute_zones(jog_pad_state_t* st, int32_t radius) {
    st->radius_px = radius;
    st->home_radius_px = (int32_t)(radius * kHomeZoneRatio);
    st->inner_boundary_px = (int32_t)(radius * kInnerZoneBoundaryRatio);
}

// Helper: Load colors from semantic theme tokens
static void load_colors(jog_pad_state_t* state, const char* /*component_scope_name*/) {
    // Use semantic theme tokens — these adapt to any theme automatically
    state->jog_color_outer_ring = theme_manager_get_color("secondary");
    state->jog_color_inner_circle = theme_manager_get_color("primary");
    // Outline buttons ask for an outlined pad: large solid rings would outweigh them.
    state->outlined =
        ThemeManager::instance().current_palette().button_style == helix::ButtonStyle::Outline;
    if (state->outlined) {
        // How much of the outline color fills each ring, of 255.
        constexpr uint8_t kOuterMix = 36;
        constexpr uint8_t kInnerMix = 90;
        const lv_color_t ground = theme_manager_get_color("card_bg");
        state->jog_color_outline = theme_manager_get_color("primary");
        state->jog_color_outer_ring = lv_color_mix(state->jog_color_outline, ground, kOuterMix);
        state->jog_color_inner_circle = lv_color_mix(state->jog_color_outline, ground, kInnerMix);
    }
    state->jog_color_home_bg = theme_manager_get_color("elevated_bg");
    state->jog_color_home_border = theme_manager_get_color("secondary");
    state->jog_color_home_text = theme_manager_get_color("text");

    // Not-homed variants: tint the ring + icon amber to signal homing is required.
    state->jog_color_home_border_unhomed = theme_manager_get_color("warning");
    state->jog_color_home_text_unhomed = theme_manager_get_color("warning");

    state->jog_color_ground = theme_manager_get_color("card_bg");

    // The ring is an accent fill, so labels and highlight start from the palette text
    // colour and shift toward its pole as 4:1 needs
    lv_color_t ring_contrast = theme_manager_get_contrast_adjusted_text(
        theme_manager_get_color("text"), state->jog_color_outer_ring);
    state->jog_color_axis_labels = ring_contrast;
    state->jog_color_distance_labels = ring_contrast;
    state->jog_color_highlight = ring_contrast;
    // The inner distance label sits on the inner circle, a different fill
    state->jog_color_inner_distance_label = theme_manager_get_contrast_adjusted_text(
        theme_manager_get_color("text"), state->jog_color_inner_circle);

    spdlog::debug("[JogPad] Colors loaded from theme tokens ({} mode)",
                  theme_manager_is_dark_mode() ? "dark" : "light");
}

// Helper: Calculate angle from center point (0° = North, clockwise)
static float calculate_angle(int32_t dx, int32_t dy) {
    // atan2 gives us angle with 0° = East, counter-clockwise
    // We need 0° = North, clockwise
    float angle =
        atan2f(static_cast<float>(dx), static_cast<float>(-dy)) * 180.0f / static_cast<float>(M_PI);
    if (angle < 0)
        angle += 360.0f;
    return angle;
}

// Helper: Convert our angle system (0°=North, CW) to LVGL's (0°=East, CW)
static int convert_angle_to_lvgl(int our_angle) {
    // Our system: 0°=North (top), LVGL: 0°=East (right)
    // Rotate by -90° (subtract 90, or equivalently add 270)
    return (our_angle + 270) % 360;
}

// Helper: Determine jog direction from angle (8 wedges of 45° each)
static JogDirection angle_to_direction(float angle) {
    // Wedge boundaries (centered on cardinals):
    // N: 337.5-22.5°, NE: 22.5-67.5°, E: 67.5-112.5°, SE: 112.5-157.5°
    // S: 157.5-202.5°, SW: 202.5-247.5°, W: 247.5-292.5°, NW: 292.5-337.5°

    if (angle >= 337.5f || angle < 22.5f)
        return JogDirection::N;
    else if (angle >= 22.5f && angle < 67.5f)
        return JogDirection::NE;
    else if (angle >= 67.5f && angle < 112.5f)
        return JogDirection::E;
    else if (angle >= 112.5f && angle < 157.5f)
        return JogDirection::SE;
    else if (angle >= 157.5f && angle < 202.5f)
        return JogDirection::S;
    else if (angle >= 202.5f && angle < 247.5f)
        return JogDirection::SW;
    else if (angle >= 247.5f && angle < 292.5f)
        return JogDirection::W;
    else
        return JogDirection::NW;
}

// Helper: The four-wedge form of angle_to_direction (90° each, centered on cardinals)
static JogDirection angle_to_cardinal(float angle) {
    if (angle >= 315.0f || angle < 45.0f)
        return JogDirection::N;
    if (angle < 135.0f)
        return JogDirection::E;
    if (angle < 225.0f)
        return JogDirection::S;
    return JogDirection::W;
}

namespace helix {
JogPadZone jog_pad_zone_for_offset(int dx, int dy, int radius, const JogPadZoneOptions& options) {
    JogPadZone zone{false, false, JogDirection::N, false};
    const float distance = sqrtf(static_cast<float>(dx * dx + dy * dy));
    if (distance > static_cast<float>(radius))
        return zone;

    if (distance < static_cast<float>(static_cast<int32_t>(radius * kHomeZoneRatio))) {
        zone.on_pad = options.home_zone;
        zone.home = options.home_zone;
        return zone;
    }
    zone.on_pad = true;
    const float angle = calculate_angle(dx, dy);
    zone.direction = options.cardinal_only ? angle_to_cardinal(angle) : angle_to_direction(angle);
    zone.inner =
        distance < static_cast<float>(static_cast<int32_t>(radius * kInnerZoneBoundaryRatio));
    return zone;
}
} // namespace helix

static JogPadZone jog_pad_zone_at(lv_obj_t* obj, jog_pad_state_t* st, const lv_point_t& point) {
    lv_area_t obj_coords;
    lv_obj_get_coords(obj, &obj_coords);
    int32_t width = lv_area_get_width(&obj_coords);
    int32_t center_x = obj_coords.x1 + width / 2;
    int32_t center_y = obj_coords.y1 + width / 2; // square pad: width is the height too
    int32_t radius = width / 2;

    jog_pad_recompute_zones(st, radius);
    return jog_pad_zone_for_offset(point.x - center_x, point.y - center_y, radius,
                                   st->zone_options);
}

namespace helix {
namespace {

// Drawing helpers for the pad's marks. Angles are 0° = North, clockwise.

/// Where the outer ring's distance label and dots sit, and its axis labels, of the radius.
constexpr float kOuterLabelRatio = 0.80f;
constexpr float kAxisLabelRatio = 0.755f;

lv_point_precise_t polar_point(const lv_point_t& center, float angle, float distance) {
    const float rad = (angle - 90.0f) * static_cast<float>(M_PI) / 180.0f;
    lv_point_precise_t p;
    p.x = static_cast<lv_value_precise_t>(lroundf(center.x + distance * cosf(rad)));
    p.y = static_cast<lv_value_precise_t>(lroundf(center.y + distance * sinf(rad)));
    return p;
}

// A full ring from `outer` inward to `inner`; inner 0 fills the disc.
void draw_ring(lv_layer_t* layer, const lv_point_t& center, int32_t outer, int32_t inner,
               lv_color_t color) {
    lv_draw_arc_dsc_t dsc;
    lv_draw_arc_dsc_init(&dsc);
    dsc.color = color;
    dsc.width = static_cast<uint16_t>(outer - inner);
    dsc.center = center;
    dsc.radius = static_cast<uint16_t>(outer);
    dsc.start_angle = 0;
    dsc.end_angle = 360;
    lv_draw_arc(layer, &dsc);
}

// An arrowhead pointing outward, its tip at `distance` from the center.
void draw_chevron(lv_layer_t* layer, const lv_point_t& center, float angle, float distance,
                  float half_width, lv_color_t color) {
    const float base = distance - half_width * 0.55f;
    const float spread = atan2f(half_width, base) * 180.0f / static_cast<float>(M_PI);
    const float arm = sqrtf(base * base + half_width * half_width);
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = color;
    dsc.width = std::max(2, static_cast<int>(lroundf(half_width * 0.2f)));
    dsc.round_start = 1;
    dsc.round_end = 1;
    dsc.p2 = polar_point(center, angle, distance);
    for (const float side : {-spread, spread}) {
        dsc.p1 = polar_point(center, angle + side, arm);
        lv_draw_line(layer, &dsc);
    }
}

// One ring's direction marks: an arrow on each axis and a dot on each diagonal. The NE
// dot's place belongs to the ring's distance label.
void draw_direction_marks(lv_layer_t* layer, const lv_point_t& center, float arrow_tip,
                          float half_width, float dot_distance, bool diagonals, lv_color_t mark,
                          lv_color_t fill) {
    for (const float angle : {0.0f, 90.0f, 180.0f, 270.0f}) {
        draw_chevron(layer, center, angle, arrow_tip, half_width, mark);
    }
    if (!diagonals) {
        return;
    }
    const int32_t dot_radius = std::max(2, static_cast<int>(lroundf(half_width * 0.25f)));
    for (const float angle : {135.0f, 225.0f, 315.0f}) {
        const lv_point_precise_t p = polar_point(center, angle, dot_distance);
        draw_ring(layer, {static_cast<int32_t>(p.x), static_cast<int32_t>(p.y)}, dot_radius, 0,
                  lv_color_mix(mark, fill, 170));
    }
}

// The distance label, centered on the NE diagonal at `distance` from the center.
lv_area_t distance_label_area(const lv_point_t& center, float distance, int32_t width,
                              const lv_font_t* font) {
    const lv_point_precise_t p = polar_point(center, 45.0f, distance);
    const int32_t line_height = lv_font_get_line_height(font);
    lv_area_t area;
    area.x1 = static_cast<int32_t>(p.x) - width / 2;
    area.x2 = area.x1 + width - 1;
    area.y1 = static_cast<int32_t>(p.y) - line_height / 2;
    area.y2 = area.y1 + line_height - 1;
    return area;
}

} // namespace
} // namespace helix

// Custom draw event: two smooth rings around the home button, small steps inside and
// large ones outside
//
// LVGL ARC DRAWING SYSTEM
//
// CRITICAL: LVGL arcs are NOT strokes - they are RINGS with thickness measured INWARD
//
// Parameters:
//   - `radius` = OUTER EDGE of the ring (NOT centerline!)
//   - `width` = THICKNESS measured INWARD from outer edge
//   - Inner edge = radius - width
//
// WRONG MENTAL MODEL:
//   - radius = centerline, width = stroke that extends ±width/2
//   - This is INCORRECT and will give wrong results
//
// CORRECT MENTAL MODEL:
//   - radius = outer boundary you want
//   - width = how thick inward from that boundary
//
// Example: Draw a ring from 25% to 50% of total radius:
//   Step 1: Identify boundaries
//     - Inner edge (start) = 25%
//     - Outer edge (end) = 50%
//   Step 2: Calculate parameters
//     - radius = 50% (the OUTER edge we want)
//     - width = 50% - 25% = 25% (thickness measured inward)
//   Step 3: Verify
//     - Inner edge = radius - width = 50% - 25% = 25% ✓
//     - Outer edge = radius = 50% ✓
//
// Example 2: Draw a ring from 50% to 100%:
//     - radius = 100% (outer edge at full radius)
//     - width = 100% - 50% = 50% (thickness inward)
//     - Inner edge = 100% - 50% = 50% ✓
//
// This matches how the background circles work:
//   - Full outer circle: radius = 100%, width = 100% (fills 0% to 100%)
//   - Inner overlay: radius = 50%, width = 50% (fills 0% to 50%)
//
// DO NOT confuse this with other drawing APIs that use centerline+stroke!
//
static void jog_pad_draw_cb(lv_event_t* e) {
    using namespace helix;
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    lv_layer_t* layer = lv_event_get_layer(e);
    jog_pad_state_t* state = get_state(obj);
    if (!state)
        return;

    lv_area_t obj_coords;
    lv_obj_get_coords(obj, &obj_coords);
    int32_t width = lv_area_get_width(&obj_coords);
    int32_t height = lv_area_get_height(&obj_coords);
    int32_t center_x = obj_coords.x1 + width / 2;
    int32_t center_y = obj_coords.y1 + height / 2;
    int32_t radius = width / 2;

    jog_pad_recompute_zones(state, radius);
    int32_t inner_boundary = state->inner_boundary_px;

    // Two rings, with the surface showing between them and around the home button. The
    // gaps straddle the zone edges, so a ring is drawn where its presses land.
    const lv_point_t center = {center_x, center_y};
    const int32_t half_gap = std::max<int32_t>(2, radius / 68);
    const int32_t outer_edge = inner_boundary + half_gap;
    const int32_t inner_edge = inner_boundary - half_gap;
    draw_ring(layer, center, radius, 0, state->jog_color_ground);
    draw_ring(layer, center, radius, outer_edge, state->jog_color_outer_ring);
    draw_ring(layer, center, inner_edge, state->home_radius_px + 2 * half_gap,
              state->jog_color_inner_circle);
    if (state->outlined) {
        for (const int32_t edge : {radius, outer_edge + 2, inner_edge}) {
            draw_ring(layer, center, edge, edge - 2, state->jog_color_outline);
        }
    }
    draw_direction_marks(layer, center, radius * 0.945f, radius * 0.085f, radius * kOuterLabelRatio,
                         !state->zone_options.cardinal_only, state->jog_color_axis_labels,
                         state->jog_color_outer_ring);
    const float inner_middle = (state->home_radius_px + inner_boundary) * 0.5f;
    draw_direction_marks(layer, center, radius * 0.465f, radius * 0.06f, inner_middle,
                         !state->zone_options.cardinal_only, state->jog_color_inner_distance_label,
                         state->jog_color_inner_circle);

    int32_t home_radius = state->home_radius_px;

    lv_draw_arc_dsc_t home_bg_dsc;
    lv_draw_arc_dsc_init(&home_bg_dsc);
    home_bg_dsc.color = state->jog_color_home_bg;
    home_bg_dsc.width = static_cast<uint16_t>(home_radius * 2); // Fill entire circle
    home_bg_dsc.center.x = center_x;
    home_bg_dsc.center.y = center_y;
    home_bg_dsc.radius = static_cast<uint16_t>(home_radius);
    home_bg_dsc.start_angle = 0;
    home_bg_dsc.end_angle = 360;
    lv_draw_arc(layer, &home_bg_dsc);

    if (state->zone_options.home_zone) {
        // Draw visual ring border around home area (warning-tinted when not homed)
        lv_draw_arc_dsc_t home_ring_dsc;
        lv_draw_arc_dsc_init(&home_ring_dsc);
        home_ring_dsc.color =
            state->is_homed ? state->jog_color_home_border : state->jog_color_home_border_unhomed;
        home_ring_dsc.width = 3; // Border thickness
        home_ring_dsc.center.x = center_x;
        home_ring_dsc.center.y = center_y;
        home_ring_dsc.radius = static_cast<uint16_t>(home_radius);
        home_ring_dsc.start_angle = 0;
        home_ring_dsc.end_angle = 360;
        lv_draw_arc(layer, &home_ring_dsc);

        lv_draw_label_dsc_t home_label_dsc;
        lv_draw_label_dsc_init(&home_label_dsc);
        home_label_dsc.color =
            state->is_homed ? state->jog_color_home_text : state->jog_color_home_text_unhomed;
        home_label_dsc.text = ICON_HOME;
        home_label_dsc.font = get_icon_font(radius);
        home_label_dsc.align = LV_TEXT_ALIGN_CENTER;

        lv_area_t home_label_area =
            helix::jog_pad_home_icon_area(center_x, center_y, home_radius, home_label_dsc.font);
        lv_draw_label(layer, &home_label_dsc, &home_label_area);
    }

    lv_draw_label_dsc_t label_dsc;
    lv_draw_label_dsc_init(&label_dsc);
    // Name the object on the descriptor, as lv_obj_init_draw_label_dsc() does
    // for the built-in widgets: LV_EVENT_DRAW_TASK_ADDED is sent only for
    // tasks whose descriptor carries one.
    label_dsc.base.obj = obj;
    // On threaded builds the draw task outlives this callback and reads the
    // text on the render thread, so the task must own a copy of the string.
    label_dsc.text_local = 1;
    label_dsc.font = get_distance_font(radius);
    label_dsc.align = LV_TEXT_ALIGN_CENTER;

    lv_area_t label_area;

    const int32_t dist_label_w = static_cast<int32_t>(radius * 0.30f);

    // Distance labels from current mode (Fine: 0.1/1, Coarse: 1/10, Turbo: 10/50)
    const auto& mode_dist = get_jog_mode_distances(state->current_mode);
    const char* inner_label = mode_dist.inner_label;
    const char* outer_label = mode_dist.outer_label;

    label_dsc.text = inner_label;
    label_dsc.color = state->jog_color_inner_distance_label;
    label_area = distance_label_area(center, inner_middle, dist_label_w, label_dsc.font);
    lv_draw_label(layer, &label_dsc, &label_area);

    label_dsc.text = outer_label;
    label_dsc.color = state->jog_color_distance_labels;
    label_area =
        distance_label_area(center, radius * kOuterLabelRatio, dist_label_w, label_dsc.font);
    lv_draw_label(layer, &label_dsc, &label_area);

    // Draw axis labels (cardinal directions) with scaled font
    // These are string literals, so the render thread can read them straight
    // from the task and lv_draw_label need not strdup each one per redraw.
    label_dsc.text_local = 0;
    label_dsc.color = state->jog_color_axis_labels;
    label_dsc.font = get_label_font(radius);

    // Scale axis label positions and sizes proportionally
    int32_t axis_label_w = (int32_t)(radius * 0.18f);
    int32_t axis_label_h = (int32_t)(radius * 0.14f);
    int32_t axis_offset = (int32_t)(radius * 0.08f);

    // Y+ (North)
    label_dsc.text = "Y+";
    label_area.x1 = center_x - axis_label_w / 2;
    label_area.y1 = (int32_t)(center_y - radius * kAxisLabelRatio) - axis_offset;
    label_area.x2 = label_area.x1 + axis_label_w;
    label_area.y2 = label_area.y1 + axis_label_h;
    lv_draw_label(layer, &label_dsc, &label_area);

    // X+ (East)
    label_dsc.text = "X+";
    label_area.x1 = (int32_t)(center_x + radius * kAxisLabelRatio) - axis_label_w / 2;
    label_area.y1 = center_y - axis_offset;
    label_area.x2 = label_area.x1 + axis_label_w;
    label_area.y2 = label_area.y1 + axis_label_h;
    lv_draw_label(layer, &label_dsc, &label_area);

    // Y- (South)
    label_dsc.text = "Y-";
    label_area.x1 = center_x - axis_label_w / 2;
    label_area.y1 = (int32_t)(center_y + radius * kAxisLabelRatio) - axis_offset;
    label_area.x2 = label_area.x1 + axis_label_w;
    label_area.y2 = label_area.y1 + axis_label_h;
    lv_draw_label(layer, &label_dsc, &label_area);

    // X- (West)
    label_dsc.text = "X-";
    label_area.x1 = (int32_t)(center_x - radius * kAxisLabelRatio) - axis_label_w / 2;
    label_area.y1 = center_y - axis_offset;
    label_area.x2 = label_area.x1 + axis_label_w;
    label_area.y2 = label_area.y1 + axis_label_h;
    lv_draw_label(layer, &label_dsc, &label_area);

    if (state->is_pressed) {
        if (state->pressed_is_home) {
            lv_draw_arc_dsc_t highlight_dsc;
            lv_draw_arc_dsc_init(&highlight_dsc);
            highlight_dsc.color = state->jog_color_highlight;
            highlight_dsc.opa = LV_OPA_60;
            int32_t highlight_home_radius = state->home_radius_px;
            highlight_dsc.width = static_cast<uint16_t>(highlight_home_radius * 2);
            highlight_dsc.center.x = center_x;
            highlight_dsc.center.y = center_y;
            highlight_dsc.radius = static_cast<uint16_t>(highlight_home_radius);
            highlight_dsc.start_angle = 0;
            highlight_dsc.end_angle = 360;
            lv_draw_arc(layer, &highlight_dsc);
        } else {
            // Highlight directional wedge (45° segment, 90° on a cardinal-only pad)
            // Map direction enum to angle in our coordinate system (0°=North, CW)
            // Enum order: N=0, S=1, E=2, W=3, NE=4, NW=5, SE=6, SW=7
            // Angle mapping: N=0°, NE=45°, E=90°, SE=135°, S=180°, SW=225°, W=270°, NW=315°
            int direction_angles[] = {0, 180, 90, 270, 45, 315, 135, 225};
            int our_wedge_center = direction_angles[static_cast<int>(state->pressed_direction)];
            const bool cardinal = state->zone_options.cardinal_only;
            int our_wedge_start = our_wedge_center - (cardinal ? 45 : 22); // half wedge per side
            int our_wedge_end = our_wedge_center + (cardinal ? 45 : 23);

            // Convert to LVGL's coordinate system (0°=East, CW)
            int lvgl_start = convert_angle_to_lvgl(our_wedge_start);
            int lvgl_end = convert_angle_to_lvgl(our_wedge_end);

            lv_draw_arc_dsc_t highlight_dsc;
            lv_draw_arc_dsc_init(&highlight_dsc);
            highlight_dsc.color = state->jog_color_highlight;
            highlight_dsc.opa = LV_OPA_60;

            if (state->pressed_is_inner) {
                // Inner zone: Draw arc ring from 25% to 60%
                int32_t highlight_inner_boundary = state->inner_boundary_px;
                int32_t home_edge = state->home_radius_px;

                highlight_dsc.width =
                    static_cast<uint16_t>(highlight_inner_boundary - home_edge); // 35% thickness
                highlight_dsc.center.x = center_x;
                highlight_dsc.center.y = center_y;
                highlight_dsc.radius =
                    static_cast<uint16_t>(highlight_inner_boundary); // 60% outer edge
                highlight_dsc.start_angle = lvgl_start;
                highlight_dsc.end_angle = lvgl_end;
                lv_draw_arc(layer, &highlight_dsc);
            } else {
                // Outer zone: Draw arc ring from 60% to 100%
                int32_t highlight_outer_inner_boundary = state->inner_boundary_px;

                highlight_dsc.width =
                    static_cast<uint16_t>(radius - highlight_outer_inner_boundary); // 40% thickness
                highlight_dsc.center.x = center_x;
                highlight_dsc.center.y = center_y;
                highlight_dsc.radius = static_cast<uint16_t>(radius); // 100% outer edge
                highlight_dsc.start_angle = lvgl_start;
                highlight_dsc.end_angle = lvgl_end;
                lv_draw_arc(layer, &highlight_dsc);
            }
        }
    }

    // Disabled state: overlay a translucent scrim so the pad visibly reads as
    // unavailable. Presses are already blocked upstream (LVGL's input handling
    // skips LV_STATE_DISABLED objects), so this is purely the visual cue.
    if (lv_obj_has_state(obj, LV_STATE_DISABLED)) {
        lv_draw_arc_dsc_t scrim_dsc;
        lv_draw_arc_dsc_init(&scrim_dsc);
        scrim_dsc.color = theme_manager_get_color("elevated_bg");
        scrim_dsc.opa = LV_OPA_70;
        scrim_dsc.width = static_cast<uint16_t>(radius * 2); // Fill entire circle
        scrim_dsc.center.x = center_x;
        scrim_dsc.center.y = center_y;
        scrim_dsc.radius = static_cast<uint16_t>(radius);
        scrim_dsc.start_angle = 0;
        scrim_dsc.end_angle = 360;
        lv_draw_arc(layer, &scrim_dsc);
    }
}

// One hold repeat: re-fire the jog captured at press. The callback's return
// value decides whether repeats continue (false = the jog was refused or
// fully clamped, e.g. the axis is at its envelope edge).
static bool jog_pad_repeat_fire(void* user_data) {
    lv_obj_t* obj = static_cast<lv_obj_t*>(user_data);
    jog_pad_state_t* state = get_state(obj);
    if (!state || !state->jog_callback) {
        return false;
    }
    const bool is_repeat = state->hold_repeated;
    state->hold_repeated = true;
    return state->jog_callback(state->pressed_direction, state->hold_distance_mm, is_repeat,
                               state->jog_user_data);
}

// Press event: Track pressed zone for visual feedback, arm hold-to-repeat on
// directional zones (the home button never repeats)
static void jog_pad_press_cb(lv_event_t* e) {
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    jog_pad_state_t* state = get_state(obj);
    if (!state)
        return;

    lv_point_t point;
    lv_indev_t* indev = lv_indev_active();
    lv_indev_get_point(indev, &point);

    const JogPadZone zone = jog_pad_zone_at(obj, state, point);
    state->is_pressed = zone.on_pad;
    if (!zone.on_pad) {
        // This press starts no hold, and the previous hold's swallow state
        // must not survive into it: only begin() resets fired_.
        state->hold_timer.cancel();
        return;
    }

    state->pressed_is_home = zone.home;
    state->pressed_is_inner = zone.inner;
    state->pressed_direction = zone.direction;

    if (!zone.home) {
        // Capture the ring distance under the press point; the repeat re-fires
        // this zone until release, refusal or a slide into another zone.
        const auto& mode_dist = get_jog_mode_distances(state->current_mode);
        state->hold_distance_mm = zone.inner ? mode_dist.inner : mode_dist.outer;
        state->hold_repeated = false;
        state->hold_timer.begin(&jog_pad_repeat_fire, obj);
    } else {
        // A home tap never repeats; an earlier hold whose click was dropped
        // must not swallow it.
        state->hold_timer.cancel();
    }

    lv_obj_invalidate(obj); // Trigger redraw
}

// Pressing event (finger moved while held): repeats target the zone under the
// press point, so a slide into a different zone or off the circle stops them.
// The swallow state survives: a release after a repeated hold must not fire
// one more click jog.
static void jog_pad_pressing_cb(lv_event_t* e) {
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    jog_pad_state_t* state = get_state(obj);
    if (!state || !state->hold_timer.ticking())
        return;

    lv_point_t point;
    lv_indev_t* indev = lv_indev_active();
    lv_indev_get_point(indev, &point);

    const JogPadZone zone = jog_pad_zone_at(obj, state, point);
    if (!zone.on_pad || zone.home || zone.direction != state->pressed_direction ||
        zone.inner != state->pressed_is_inner) {
        state->hold_timer.stop_ticking();
    }
}

// Release event: Clear press state, stop repeats (keeping the swallow answer
// for the CLICKED that follows)
static void jog_pad_release_cb(lv_event_t* e) {
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    jog_pad_state_t* state = get_state(obj);
    if (!state)
        return;

    state->hold_timer.release();

    if (state->is_pressed) {
        state->is_pressed = false;
        // Trigger redraw to remove highlight
        lv_obj_invalidate(obj);
    }
}

// Press lost (finger slid off the widget or the press was taken by a scroll):
// stop repeats and forget them - no CLICKED follows, so nothing to swallow
static void jog_pad_press_lost_cb(lv_event_t* e) {
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    jog_pad_state_t* state = get_state(obj);
    if (!state)
        return;

    state->hold_timer.cancel();

    if (state->is_pressed) {
        state->is_pressed = false;
        lv_obj_invalidate(obj);
    }
}

// Click event: Detect zone and trigger jog
static void jog_pad_click_cb(lv_event_t* e) {
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    jog_pad_state_t* state = get_state(obj);
    if (!state)
        return;

    // A hold that repeated must not add one extra jog on release.
    if (state->hold_timer.swallow_click()) {
        state->hold_timer.cancel();
        spdlog::debug("[JogPad] Click swallowed after hold repeat");
        return;
    }
    state->hold_timer.cancel();

    lv_point_t point;
    lv_indev_t* indev = lv_indev_active();
    lv_indev_get_point(indev, &point);

    const JogPadZone zone = jog_pad_zone_at(obj, state, point);
    if (!zone.on_pad)
        return;

    if (zone.home) {
        if (state->home_callback) {
            state->home_callback(state->home_user_data);
        }
        spdlog::debug("[JogPad] Home button clicked");
        return;
    }

    // Zone boundary: inner ring (25-60%), outer ring (60-100%)
    const auto& mode_dist = get_jog_mode_distances(state->current_mode);
    float jog_dist = zone.inner ? mode_dist.inner : mode_dist.outer;

    if (state->jog_callback) {
        state->jog_callback(zone.direction, jog_dist, /*is_repeat=*/false, state->jog_user_data);
    }

    const char* dir_names[] = {"N(+Y)",    "S(-Y)",    "E(+X)",    "W(-X)",
                               "NE(+X+Y)", "NW(-X+Y)", "SE(+X-Y)", "SW(-X-Y)"};
    spdlog::debug("[JogPad] Jog: {} {:.1f}mm", dir_names[static_cast<int>(zone.direction)],
                  jog_dist);
}

// Cleanup callback: Free allocated state
static void jog_pad_delete_cb(lv_event_t* e) {
    lv_obj_t* obj = (lv_obj_t*)lv_event_get_target(e);
    // lv_free() never runs destructors, so the hold timer must be torn down
    // here by hand before the state memory goes away.
    if (jog_pad_state_t* state = get_state(obj)) {
        state->hold_timer.teardown();
    }
    // Transfer ownership to RAII wrapper - automatic cleanup
    lvgl_unique_ptr<jog_pad_state_t> state(get_state(obj));
    lv_obj_set_user_data(obj, nullptr);
    // state automatically freed via ~unique_ptr() when function exits
}

// Public API Implementation
namespace helix {
lv_area_t jog_pad_home_icon_area(int32_t center_x, int32_t center_y, int32_t home_radius,
                                 const lv_font_t* font) {
    int32_t icon_half_w = (int32_t)(home_radius * 0.6f);
    int32_t icon_half_h = lv_font_get_line_height(font) / 2;
    lv_area_t area;
    area.x1 = center_x - icon_half_w;
    area.y1 = center_y - icon_half_h;
    area.x2 = center_x + icon_half_w;
    area.y2 = center_y + icon_half_h;
    return area;
}
} // namespace helix

lv_obj_t* ui_jog_pad_create(lv_obj_t* parent) {
    lv_obj_t* obj = lv_obj_create(parent);
    if (!obj)
        return nullptr;

    auto state_ptr = lvgl_make_unique<jog_pad_state_t>();
    if (!state_ptr) {
        helix::ui::safe_delete(obj);
        return nullptr;
    }

    jog_pad_state_t* state = state_ptr.get();

    state->current_mode = JogMode::Coarse;
    state->is_homed = false; // Printer boots unhomed; observer updates this
    state->zone_options = helix::JogPadZoneOptions{};

    load_colors(state, "motion_panel");

    // Transfer ownership to LVGL widget
    lv_obj_set_user_data(obj, state_ptr.release());

    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_radius(obj, 160, 0); // Circular appearance
    lv_obj_set_scrollable(obj, false);
    lv_obj_set_clickable(obj, true);

    lv_obj_add_event_cb(obj, jog_pad_draw_cb, LV_EVENT_DRAW_POST, nullptr);
    lv_obj_add_event_cb(obj, jog_pad_press_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(obj, jog_pad_pressing_cb, LV_EVENT_PRESSING, nullptr);
    lv_obj_add_event_cb(obj, jog_pad_release_cb, LV_EVENT_RELEASED, nullptr);
    lv_obj_add_event_cb(obj, jog_pad_press_lost_cb, LV_EVENT_PRESS_LOST, nullptr);
    lv_obj_add_event_cb(obj, jog_pad_click_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_add_event_cb(obj, jog_pad_delete_cb, LV_EVENT_DELETE, nullptr);
    // A theme switch reports a style change to every widget; the pad draws its own colors.
    lv_obj_add_event_cb(
        obj,
        [](lv_event_t* e) {
            lv_obj_t* pad = lv_event_get_target_obj(e);
            if (jog_pad_state_t* pad_state = get_state(pad)) {
                load_colors(pad_state, "motion_panel");
                lv_obj_invalidate(pad);
            }
        },
        LV_EVENT_STYLE_CHANGED, nullptr);

    spdlog::debug("[JogPad] Widget created");
    return obj;
}

void ui_jog_pad_set_jog_callback(lv_obj_t* obj, jog_pad_jog_cb_t cb, void* user_data) {
    jog_pad_state_t* state = get_state(obj);
    if (state) {
        state->jog_callback = cb;
        state->jog_user_data = user_data;
    }
}

// NAMESPACE_OK: joins this header's global ui_jog_pad_* free-function API
void ui_jog_pad_stop_repeat(lv_obj_t* obj) {
    jog_pad_state_t* state = get_state(obj);
    if (state) {
        state->hold_timer.cancel();
    }
}

void ui_jog_pad_set_home_callback(lv_obj_t* obj, jog_pad_home_cb_t cb, void* user_data) {
    jog_pad_state_t* state = get_state(obj);
    if (state) {
        state->home_callback = cb;
        state->home_user_data = user_data;
    }
}

void ui_jog_pad_set_mode(lv_obj_t* obj, JogMode mode) {
    jog_pad_state_t* state = get_state(obj);
    if (state && static_cast<int>(mode) >= 0 && static_cast<int>(mode) < kJogModeCount) {
        state->current_mode = mode;
    }
}

JogMode ui_jog_pad_get_mode(lv_obj_t* obj) {
    jog_pad_state_t* state = get_state(obj);
    return state ? state->current_mode : JogMode::Coarse;
}

// NAMESPACE_OK: joins this header's global ui_jog_pad_* free-function API
void ui_jog_pad_set_zone_options(lv_obj_t* obj, const helix::JogPadZoneOptions& options) {
    jog_pad_state_t* state = get_state(obj);
    if (state) {
        state->zone_options = options;
        lv_obj_invalidate(obj);
    }
}

void ui_jog_pad_set_homed(lv_obj_t* obj, bool homed) {
    jog_pad_state_t* state = get_state(obj);
    if (!state || state->is_homed == homed)
        return; // No change — avoid a redundant redraw
    state->is_homed = homed;
    lv_obj_invalidate(obj); // Redraw the center home button in its new color
}

bool helix::ui::jog_pad_is_homed(lv_obj_t* obj) {
    jog_pad_state_t* state = get_state(obj);
    return state && state->is_homed;
}

void ui_jog_pad_set_enabled(lv_obj_t* obj, bool enabled) {
    if (!obj)
        return;
    bool currently_disabled = lv_obj_has_state(obj, LV_STATE_DISABLED);
    if (enabled == !currently_disabled)
        return; // No change — avoid a redundant redraw
    if (enabled) {
        lv_obj_remove_state(obj, LV_STATE_DISABLED);
    } else {
        lv_obj_add_state(obj, LV_STATE_DISABLED);
    }
    lv_obj_invalidate(obj); // Redraw with/without the disabled scrim
}
