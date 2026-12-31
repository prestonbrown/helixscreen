// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The theme's progress_style: how a progress_bar's track and fill are drawn.

#include "theme_manager.h"

#include <initializer_list>

namespace {

/// How far a sweep fill's start leans from the accent toward the card: 55%.
constexpr uint8_t kSweepStartCardMix = 140;

/// The glow fill's halo, in px, and its strength.
constexpr int kGlowWidth = 10;
constexpr lv_opa_t kGlowOpa = LV_OPA_60;

/// The glass track: white over a dark card, black over a light one, faint.
constexpr lv_opa_t kGlassTrackOpaDark = 18;  // ~7%
constexpr lv_opa_t kGlassTrackOpaLight = 15; // ~6%
/// The glass track's inner shadow at its top edge.
constexpr lv_opa_t kGlassShadeOpaDark = LV_OPA_40;
constexpr lv_opa_t kGlassShadeOpaLight = LV_OPA_20;
/// The glass fill's highlight along its top edge and shade along its bottom.
constexpr lv_opa_t kGlassLighten = 89; // ~35%
constexpr lv_opa_t kGlassDarken = 38;  // ~15%

/// The glow cap: the accent most of the way to white.
constexpr lv_opa_t kCapLighten = 150;

// A style holds a gradient by pointer, so each role's lives here.
lv_grad_dsc_t g_track_grad;
lv_grad_dsc_t g_fill_grad;

void set_vertical_grad(lv_grad_dsc_t& grad, std::initializer_list<lv_grad_stop_t> stops) {
    grad = {};
    grad.dir = LV_GRAD_DIR_VER;
    grad.extend = LV_GRAD_EXTEND_PAD;
    for (const lv_grad_stop_t& stop : stops) {
        grad.stops[grad.stops_count++] = stop;
    }
}

} // namespace

helix::ProgressLook helix::progress_look(const ThemePalette& p) {
    ProgressLook look;
    look.track = p.elevated_bg;
    look.fill_start = p.primary;
    look.fill_end = p.primary;
    switch (p.progress_style) {
    case ProgressStyle::Sweep:
        look.fill_start = lv_color_mix(p.card_bg, p.primary, kSweepStartCardMix);
        look.motion = ProgressMotion::Sheen;
        break;
    case ProgressStyle::Flat:
        break;
    case ProgressStyle::Glow:
        look.height_token = "progress_bar_height_glow";
        look.glow_width = kGlowWidth;
        look.cap = lv_color_lighten(p.primary, kCapLighten);
        look.motion = ProgressMotion::Pulse;
        break;
    case ProgressStyle::Glass:
        look.height_token = "progress_bar_height_glass";
        look.track = p.dark ? lv_color_white() : lv_color_black();
        look.track_opa = p.dark ? kGlassTrackOpaDark : kGlassTrackOpaLight;
        look.track_shade = lv_color_black();
        look.track_shade_opa = p.dark ? kGlassShadeOpaDark : kGlassShadeOpaLight;
        look.fill_lit = ProgressLook::Lit{lv_color_lighten(p.primary, kGlassLighten),
                                          lv_color_darken(p.primary, kGlassDarken)};
        break;
    }
    return look;
}

void helix::configure_progress_track(lv_style_t* style, const ThemePalette& palette) {
    const ProgressLook look = progress_look(palette);
    // Unset before the theme's tokens are registered; the next palette sets it.
    if (const int32_t h = theme_manager_get_spacing(look.height_token); h > 0) {
        lv_style_set_height(style, h);
    }
    lv_style_set_radius(style, LV_RADIUS_CIRCLE);
    // The track is the color dialogs are filled with, so its outline shows the unfilled length.
    lv_style_set_border_width(style, look.track_shade ? 0 : 1);
    lv_style_set_border_opa(style, LV_OPA_COVER);
    lv_style_set_border_color(style, helix::field_outline_color(
                                         palette.text_subtle, palette.screen_bg, palette.overlay_bg,
                                         palette.card_bg, palette.elevated_bg));
    lv_style_set_pad_all(style, 0);
    lv_style_set_bg_color(style, look.track);
    lv_style_set_bg_opa(style, look.track_shade ? LV_OPA_COVER : look.track_opa);
    if (look.track_shade) {
        set_vertical_grad(g_track_grad, {{*look.track_shade, look.track_shade_opa, 0},
                                         {look.track, look.track_opa, 128},
                                         {look.track, look.track_opa, 255}});
        lv_style_set_bg_grad(style, &g_track_grad);
    }
}

void helix::configure_progress_indicator(lv_style_t* style, const ThemePalette& palette) {
    const ProgressLook look = progress_look(palette);
    lv_style_set_radius(style, LV_RADIUS_CIRCLE);
    lv_style_set_bg_color(style, look.fill_end);
    lv_style_set_bg_opa(style, LV_OPA_COVER);
    lv_style_set_bg_grad_dir(style, LV_GRAD_DIR_NONE);
    if (look.fill_lit) {
        set_vertical_grad(g_fill_grad, {{look.fill_lit->top, LV_OPA_COVER, 0},
                                        {look.fill_end, LV_OPA_COVER, 128},
                                        {look.fill_lit->bottom, LV_OPA_COVER, 255}});
        lv_style_set_bg_grad(style, &g_fill_grad);
    }
    if (look.glow_width > 0) {
        lv_style_set_shadow_width(style, look.glow_width);
        lv_style_set_shadow_color(style, look.fill_end);
        lv_style_set_shadow_opa(style, kGlowOpa);
        lv_style_set_shadow_spread(style, 0);
    } else {
        lv_style_set_shadow_opa(style, LV_OPA_TRANSP);
    }
}
