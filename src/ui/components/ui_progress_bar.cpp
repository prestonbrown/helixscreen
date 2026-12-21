// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_progress_bar.h"

#include "ui_animations_pref.h"

#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_utils.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_bar_parser.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace {

/// Where the bar's fill ends, in px: everything right of it is the unfilled span.
int32_t fill_end_x(lv_obj_t* bar, const lv_area_t& track) {
    const int32_t min_val = lv_bar_get_min_value(bar);
    const int32_t range = lv_bar_get_max_value(bar) - min_val;
    const int32_t val =
        std::clamp<int32_t>(lv_bar_get_value(bar) - min_val, 0, std::max<int32_t>(range, 0));
    if (range <= 0) {
        return track.x1;
    }
    return track.x1 +
           static_cast<int32_t>(static_cast<int64_t>(lv_area_get_width(&track)) * val / range);
}

/// Keeps an estimate bar redrawing while it is on screen with an unfilled span
/// to sweep. It stops itself otherwise, and the next draw that has something to
/// sweep starts it again, so nothing ticks for a bar nobody can see or a full
/// one. LVGL deletes it with the bar.
void sweep_tick(void* var, int32_t /*value*/) {
    auto* bar = static_cast<lv_obj_t*>(var);
    if (!lv_obj_is_visible(bar) || lv_bar_get_value(bar) >= lv_bar_get_max_value(bar)) {
        lv_anim_delete(bar, sweep_tick);
        lv_obj_invalidate(bar);
        return;
    }
    lv_obj_invalidate(bar);
}

/// Starts @p tick on @p bar unless it already runs: one tick per @p period_ms
/// divided into @p steps. LVGL calls the exec callback only when the value
/// changes, so @p steps sets how often the bar redraws in a pass.
void ensure_ticking(lv_obj_t* bar, lv_anim_exec_xcb_t tick, uint32_t period_ms, int32_t steps) {
    if (lv_anim_get(bar, tick)) {
        return;
    }
    lv_anim_t a;
    lv_anim_init(&a);
    lv_anim_set_var(&a, bar);
    lv_anim_set_exec_cb(&a, tick);
    lv_anim_set_values(&a, 0, steps);
    lv_anim_set_duration(&a, period_ms);
    // Started from inside a draw; applying the first value now would invalidate
    // the bar mid-render.
    lv_anim_set_early_apply(&a, false);
    lv_anim_set_repeat_count(&a, LV_ANIM_REPEAT_INFINITE);
    lv_anim_start(&a);
}

/// The estimate bar's liveness cue: a soft band of the theme text colour that
/// sweeps the unfilled span, left to right, pass after pass. The value is an
/// estimate that can sit still through a long phase, so the motion has to come
/// from the bar itself; the fill is left alone because it is what has been done.
void on_progress_bar_draw_sweep(lv_event_t* e) {
    auto* bar = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    lv_layer_t* layer = lv_event_get_layer(e);
    if (!bar || !layer) {
        return;
    }

    lv_area_t track;
    lv_obj_get_coords(bar, &track);
    const int32_t span_x1 = fill_end_x(bar, track);
    const helix::ui::SweepBand band =
        helix::ui::progress_sweep_band(span_x1, track.x2 - span_x1 + 1, lv_tick_get());
    if (band.x2 < band.x1) {
        return;
    }

    if (band.strength > 0) {
        const lv_area_t area{band.x1, track.y1, band.x2, track.y2};
        // The theme's text colour reads on the track in light and dark themes alike.
        const lv_color_t c = theme_manager_get_color("text");
        const auto peak = static_cast<lv_opa_t>(LV_OPA_30 * band.strength / 255);
        lv_draw_rect_dsc_t dsc;
        lv_draw_rect_dsc_init(&dsc);
        dsc.radius = lv_obj_get_style_radius(bar, LV_PART_MAIN);
        dsc.bg_grad.dir = LV_GRAD_DIR_HOR;
        dsc.bg_grad.stops_count = 3;
        dsc.bg_grad.stops[0] = {c, LV_OPA_TRANSP, 0};
        dsc.bg_grad.stops[1] = {c, peak, 128};
        dsc.bg_grad.stops[2] = {c, LV_OPA_TRANSP, 255};
        dsc.bg_opa = LV_OPA_COVER;
        lv_draw_rect(layer, &dsc, &area);
    }

    // A value per millisecond: the sweep moves every frame.
    ensure_ticking(bar, sweep_tick, helix::ui::kProgressSweepPeriodMs,
                   static_cast<int32_t>(helix::ui::kProgressSweepPeriodMs));
}

// progress_bar_core: an lv_bar wearing the theme's progress_style.

/// A sheen="true" bar's draw callback carries this address as its user data.
const int kSheenOn = 1;

/// The look of every progress bar under the theme on screen.
helix::ProgressLook current_look() {
    return helix::progress_look(ThemeManager::instance().current_palette());
}

/// The redraw rate of a moving bar: 25 a second keeps a 1-core board's load light.
constexpr int32_t kMotionFrameMs = 40;

/// How far the glow cap stands past the fill on each side, and its halo, in px.
constexpr int32_t kCapOverhang = 2;
constexpr int32_t kCapHalo = 8;

/// The cap's dimmest point in a breath; the brightest is full strength.
constexpr lv_opa_t kCapPulseLow = 140;

/// The sheen band's strongest white, over the fill.
constexpr lv_opa_t kSheenPeak = LV_OPA_40;

/// The filled part of @p bar, or an empty area (x2 < x1) with nothing filled.
lv_area_t fill_area(lv_obj_t* bar) {
    lv_area_t area;
    lv_obj_get_coords(bar, &area);
    area.x2 = fill_end_x(bar, area) - 1;
    return area;
}

/// Part-way done: a bar at its start or at its end has nothing to animate.
bool part_way(lv_obj_t* bar) {
    const int32_t v = lv_bar_get_value(bar);
    return v > lv_bar_get_min_value(bar) && v < lv_bar_get_max_value(bar);
}

/// The glow cap's square, centred on the fill's leading edge.
lv_area_t cap_area(const lv_area_t& fill) {
    const int32_t h = lv_area_get_height(&fill);
    const int32_t r = h / 2 + kCapOverhang;
    const int32_t cx = std::max(fill.x1 + h / 2, fill.x2 - h / 2);
    const int32_t cy = fill.y1 + h / 2;
    return {cx - r, cy - r, cx + r, cy + r};
}

/// What a moving bar redraws each frame: the fill for the sheen, the cap and its
/// halo for the pulse.
lv_area_t motion_area(lv_obj_t* bar, const helix::ProgressLook& look) {
    lv_area_t area = fill_area(bar);
    if (look.motion == helix::ProgressMotion::Pulse) {
        area = cap_area(area);
        lv_area_increase(&area, kCapHalo, kCapHalo);
    }
    return area;
}

/// Whether @p bar has motion to show under @p look: the Animations preference
/// is on (its default is off on the boards whose tier cannot afford it), it is
/// part-way done, and a sheen needs a fill wide enough to carry its band, while
/// a pulse breathes on any fill.
bool shows_motion(lv_obj_t* bar, const helix::ProgressLook& look) {
    if (look.motion == helix::ProgressMotion::Still || !part_way(bar) ||
        !helix::ui::animations_enabled(helix::ui::animations_pref_subject())) {
        return false;
    }
    if (look.motion != helix::ProgressMotion::Sheen) {
        return true;
    }
    const lv_area_t fill = fill_area(bar);
    const helix::ui::SweepBand band = helix::ui::progress_sweep_band(
        fill.x1, lv_area_get_width(&fill), 0, helix::ui::kProgressSheenPeriodMs);
    return band.x2 >= band.x1;
}

/// Keeps a sheen="true" bar's sheen or pulse moving while it is on screen and
/// has motion to show. It stops itself otherwise, clearing the last frame, and
/// the next draw that has something to move starts it again.
void motion_tick(void* var, int32_t /*value*/) {
    auto* bar = static_cast<lv_obj_t*>(var);
    const helix::ProgressLook look = current_look();
    if (!shows_motion(bar, look) || !lv_obj_is_visible(bar)) {
        lv_anim_delete(bar, motion_tick);
        lv_obj_invalidate(bar);
        return;
    }
    const lv_area_t area = motion_area(bar, look);
    lv_obj_invalidate_area(bar, &area);
}

/// A sweep fill runs from its muted start to the accent across the filled
/// length. The fill's own draw task carries the gradient, so it spans the fill
/// rather than the whole bar and LVGL draws it without an offscreen layer.
void on_core_draw_task_added(lv_event_t* e) {
    lv_draw_task_t* task = lv_event_get_draw_task(e);
    const auto* base = static_cast<const lv_draw_dsc_base_t*>(lv_draw_task_get_draw_dsc(task));
    if (!base || base->part != LV_PART_INDICATOR ||
        lv_draw_task_get_type(task) != LV_DRAW_TASK_TYPE_FILL) {
        return;
    }
    const helix::ProgressLook look = current_look();
    if (lv_color_eq(look.fill_start, look.fill_end)) {
        return;
    }
    lv_draw_fill_dsc_t* fill = lv_draw_task_get_fill_dsc(task);
    fill->grad.dir = LV_GRAD_DIR_HOR;
    fill->grad.stops_count = 2;
    fill->grad.stops[0] = {look.fill_start, LV_OPA_COVER, 0};
    fill->grad.stops[1] = {look.fill_end, LV_OPA_COVER, 255};
}

/// Strength of the cap at @p elapsed_ms: a full breath per kProgressSheenPeriodMs.
lv_opa_t cap_pulse(uint32_t elapsed_ms) {
    const auto angle = static_cast<int16_t>((elapsed_ms % helix::ui::kProgressSheenPeriodMs) * 360 /
                                            helix::ui::kProgressSheenPeriodMs);
    const int32_t wave = lv_trigo_sin(angle) + LV_TRIGO_SIN_MAX; // 0 .. 2 * max
    return static_cast<lv_opa_t>(kCapPulseLow +
                                 (LV_OPA_COVER - kCapPulseLow) * wave / (2 * LV_TRIGO_SIN_MAX));
}

void draw_cap(lv_layer_t* layer, const lv_area_t& fill, lv_color_t cap, lv_color_t halo,
              lv_opa_t strength) {
    const lv_area_t area = cap_area(fill);
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = LV_RADIUS_CIRCLE;
    dsc.bg_color = cap;
    dsc.bg_opa = strength;
    dsc.shadow_color = halo;
    dsc.shadow_width = kCapHalo;
    dsc.shadow_opa = strength;
    lv_draw_rect(layer, &dsc, &area);
}

void draw_sheen(lv_layer_t* layer, const lv_area_t& fill, uint32_t elapsed_ms) {
    const helix::ui::SweepBand band = helix::ui::progress_sweep_band(
        fill.x1, lv_area_get_width(&fill), elapsed_ms, helix::ui::kProgressSheenPeriodMs);
    if (band.x2 < band.x1 || band.strength == 0) {
        return;
    }
    const lv_area_t area{band.x1, fill.y1, band.x2, fill.y2};
    const lv_color_t white = lv_color_white();
    const auto peak = static_cast<lv_opa_t>(kSheenPeak * band.strength / 255);
    lv_draw_rect_dsc_t dsc;
    lv_draw_rect_dsc_init(&dsc);
    dsc.radius = LV_RADIUS_CIRCLE;
    dsc.bg_grad.dir = LV_GRAD_DIR_HOR;
    dsc.bg_grad.stops_count = 3;
    dsc.bg_grad.stops[0] = {white, LV_OPA_TRANSP, 0};
    dsc.bg_grad.stops[1] = {white, peak, 128};
    dsc.bg_grad.stops[2] = {white, LV_OPA_TRANSP, 255};
    dsc.bg_opa = LV_OPA_COVER;
    lv_draw_rect(layer, &dsc, &area);
}

/// Over the fill: the glow style's cap, and on a sheen="true" bar the sheen or
/// the cap's pulse.
void on_core_draw_main_end(lv_event_t* e) {
    auto* bar = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    lv_layer_t* layer = lv_event_get_layer(e);
    if (!bar || !layer) {
        return;
    }
    const lv_area_t fill = fill_area(bar);
    if (fill.x2 < fill.x1) {
        return;
    }
    const helix::ProgressLook look = current_look();
    const bool moving = lv_event_get_user_data(e) == &kSheenOn && shows_motion(bar, look);
    const uint32_t now = lv_tick_get();
    if (look.cap) {
        const bool pulsing = moving && look.motion == helix::ProgressMotion::Pulse;
        draw_cap(layer, fill, *look.cap, look.fill_end, pulsing ? cap_pulse(now) : LV_OPA_COVER);
    }
    if (moving && look.motion == helix::ProgressMotion::Sheen) {
        draw_sheen(layer, fill, now);
    }
    if (moving) {
        ensure_ticking(bar, motion_tick, helix::ui::kProgressSheenPeriodMs,
                       static_cast<int32_t>(helix::ui::kProgressSheenPeriodMs / kMotionFrameMs));
    }
}

/// The glow cap and its halo reach past the bar's own area.
void on_core_ext_draw_size(lv_event_t* e) {
    if (current_look().cap) {
        lv_event_set_ext_draw_size(e, kCapOverhang + kCapHalo);
    }
}

void* progress_bar_core_create(lv_xml_parser_state_t* state, const char** attrs) {
    lv_obj_t* bar = lv_bar_create(static_cast<lv_obj_t*>(lv_xml_state_get_parent(state)));
    auto& theme = ThemeManager::instance();
    lv_obj_add_style(bar, theme.get_style(StyleRole::ProgressTrack), LV_PART_MAIN);
    lv_obj_add_style(bar, theme.get_style(StyleRole::ProgressIndicator), LV_PART_INDICATOR);
    lv_obj_set_send_draw_task_events(bar, true);
    const char* sheen = lv_xml_get_value_of(attrs, "sheen");
    const bool sheen_on = sheen && lv_xml_to_bool(sheen);
    lv_obj_add_event_cb(bar, on_core_draw_task_added, LV_EVENT_DRAW_TASK_ADDED, nullptr);
    lv_obj_add_event_cb(bar, on_core_draw_main_end, LV_EVENT_DRAW_MAIN_END,
                        sheen_on ? const_cast<int*>(&kSheenOn) : nullptr);
    lv_obj_add_event_cb(bar, on_core_ext_draw_size, LV_EVENT_REFR_EXT_DRAW_SIZE, nullptr);
    return bar;
}

} // namespace

bool helix::ui::progress_bar_motion_running(lv_obj_t* bar) {
    return lv_anim_get(bar, motion_tick) != nullptr;
}

void ui_progress_bar_init() {
    lv_xml_register_widget("progress_bar_core", progress_bar_core_create, lv_xml_bar_apply);
    lv_xml_register_event_cb(nullptr, "on_progress_bar_draw_sweep", on_progress_bar_draw_sweep);
    spdlog::debug("[progress_bar] Registered progress bar callbacks");
}
