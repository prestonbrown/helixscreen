// SPDX-License-Identifier: GPL-3.0-or-later
#include "glass_shading.h"
#include "platform_capabilities.h"
#include "theme_manager.h"

#include <lvgl.h>

namespace helix {

void configure_pressed_for_tier(lv_style_t* s, PlatformTier tier, const ThemePalette* ring) {
    if (!full_style_effects_allowed(tier)) {
        // A scale renders through a TRANSFORM layer. An outline draws in place
        // and moves no layout. It sits outside the widget because it is drawn
        // before the children, which cover a full-bleed card's inside edge.
        if (ring) {
            lv_style_set_outline_color(s, ring->primary);
            lv_style_set_outline_width(s, 3);
            lv_style_set_outline_pad(s, 0);
            lv_style_set_outline_opa(s, LV_OPA_COVER);
        }
        return;
    }
    lv_style_set_transform_scale_x(s, 245); // 96% scale
    lv_style_set_transform_scale_y(s, 245);
    lv_style_set_transform_pivot_x(s, LV_PCT(50)); // Scale from center
    lv_style_set_transform_pivot_y(s, LV_PCT(50));
}

namespace {

/// The glass shadow and rim width for one family of shared styles. The rim's color is drawn by
/// the glass painter from each widget's own fill, so only its width lives here.
void apply_glass(lv_style_t* s, const ThemePalette& p, const ui::GlassShadow& g) {
    lv_style_set_shadow_width(s, g.width);
    lv_style_set_shadow_offset_y(s, g.offset_y);
    lv_style_set_shadow_color(s, ui::glass_shadow_color(p.text, p.dark));
    lv_style_set_shadow_opa(s, p.dark ? g.dark_opa : ui::kGlassLightShadowOpa);
    lv_style_set_border_width(s, p.border_width > 0 ? p.border_width : 1);
}

} // namespace

void configure_card_pressed(lv_style_t* s, const ThemePalette& p) {
    configure_pressed_for_tier(s, PlatformCapabilities::detect().tier, &p);
}

// Key focus ring: wide enough to read from across a room, in the text color, which
// contrasts with every surface and button fill the theme draws (the focus token matches
// the primary button's fill). It sits inside the widget's edge, since a row in a card or
// a tile in a grid is clipped at its own bounds.
void configure_focus_ring(lv_style_t* s, const ThemePalette& p) {
    const int32_t width = p.border_width + 2;
    lv_style_set_outline_color(s, p.text);
    lv_style_set_outline_width(s, width);
    lv_style_set_outline_pad(s, -width);
    lv_style_set_outline_opa(s, LV_OPA_COVER);
}

// Edit mode: the accent color, a step wider than the focus ring, so the change reads at a glance.
void configure_focus_edit(lv_style_t* s, const ThemePalette& p) {
    const int32_t width = p.border_width + 4;
    lv_style_set_outline_color(s, p.primary);
    lv_style_set_outline_width(s, width);
    lv_style_set_outline_pad(s, -width);
    lv_style_set_outline_opa(s, LV_OPA_COVER);
}

// A slider's track is too thin to carry a ring, so the knob does, inside its own edge:
// a ring outside it would be cut off by the row the slider sits in.
void configure_focus_knob(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_border_color(s, p.text);
    lv_style_set_border_width(s, p.border_width + 2);
    lv_style_set_border_opa(s, LV_OPA_COVER);
}

// Edit mode hollows the knob into a thick accent ring: the knob is in hand. The accent
// at full opacity holds 3:1 or better against the card in both modes.
void configure_focus_knob_edit(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.card_bg);
    lv_style_set_border_color(s, p.primary);
    lv_style_set_border_width(s, p.border_width + 4);
    lv_style_set_border_opa(s, LV_OPA_COVER);
}

// LVGL's base theme rings a focused or edited track in the accent at half opacity, too
// faint to read across a room; the knob carries the cue instead.
void configure_focus_track(lv_style_t* s, const ThemePalette& /*p*/) {
    lv_style_set_outline_width(s, 0);
}

} // namespace helix

namespace style_configs {

/// Apply shadow properties from palette when shadow_width > 0
static void apply_shadow(lv_style_t* s, const ThemePalette& p) {
    if (p.shadow_width > 0) {
        lv_style_set_shadow_width(s, p.shadow_width);
        lv_style_set_shadow_opa(s, static_cast<lv_opa_t>(p.shadow_opa));
        lv_style_set_shadow_offset_y(s, p.shadow_offset_y);
        lv_style_set_shadow_color(s, p.border); // Derived from border — muted in both modes
    }
}

/// Apply border properties from palette, pre-blending the border color against
/// the widget's background so we can render at full opacity (no per-frame blend).
static void apply_border(lv_style_t* s, const ThemePalette& p, lv_color_t bg_color) {
    uint8_t mix = static_cast<uint8_t>(p.border_opacity * 255 / 100);
    lv_color_t blended = lv_color_mix(p.border, bg_color, mix);
    lv_style_set_border_color(s, blended);
    lv_style_set_border_width(s, p.border_width);
    lv_style_set_border_opa(s, LV_OPA_COVER);
}

// Base styles
void configure_card(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.card_bg);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    apply_border(s, p, p.card_bg);
    lv_style_set_radius(s, p.border_radius);
    apply_shadow(s, p);
    if (p.glass) {
        helix::apply_glass(s, p, helix::ui::kGlassSurfaceShadow);
    }
}

void configure_dialog(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.elevated_bg);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    apply_border(s, p, p.elevated_bg);
    lv_style_set_radius(s, p.border_radius);
    apply_shadow(s, p);
    if (p.glass) {
        helix::apply_glass(s, p, helix::ui::kGlassSurfaceShadow);
    }
}

void configure_obj_base(lv_style_t* s, const ThemePalette& p) {
    (void)p; // Unused - obj_base is palette-independent
    lv_style_set_bg_opa(s, LV_OPA_0);
    lv_style_set_border_width(s, 0);
    lv_style_set_pad_all(s, 0);
    lv_style_set_width(s, LV_SIZE_CONTENT);
    lv_style_set_height(s, LV_SIZE_CONTENT);
}

void configure_input_bg(lv_style_t* s, const ThemePalette& p) {
    // Outlined field: no fill, so it reads correctly on any surface (screen, card, dialog).
    lv_style_set_bg_opa(s, LV_OPA_TRANSP);
    lv_style_set_border_color(s,
                              helix::field_outline_color(p.text_subtle, p.screen_bg, p.overlay_bg,
                                                         p.card_bg, p.elevated_bg));
    lv_style_set_border_width(s, p.border_width);
    lv_style_set_border_opa(s, LV_OPA_COVER);
    lv_style_set_radius(s, p.border_radius);
    lv_style_set_text_color(s, p.text);
}

void configure_disabled(lv_style_t* s, const ThemePalette& p) {
    (void)p;
    lv_style_set_opa(s, LV_OPA_50);
}

void configure_pressed(lv_style_t* s, const ThemePalette& p) {
    helix::configure_pressed_for_tier(s, helix::PlatformCapabilities::detect().tier);
    if (p.glass) {
        // A pressed glass button sits closer to the surface: a tighter shadow.
        lv_style_set_shadow_width(s, helix::ui::kGlassPressedShadow.width);
        lv_style_set_shadow_offset_y(s, helix::ui::kGlassPressedShadow.offset_y);
    }
}

void configure_focused(lv_style_t* s, const ThemePalette& p) {
    // Focus ring sits directly on top of the border (same width from theme, no padding)
    lv_style_set_outline_color(s, p.focus);
    lv_style_set_outline_width(s, p.border_width);
    lv_style_set_outline_pad(s, 0);
    lv_style_set_outline_opa(s, LV_OPA_COVER);
}

// Text styles
void configure_text_primary(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.text);
}

void configure_text_muted(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.text_muted);
}

void configure_text_subtle(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.text_subtle);
}

// Icon styles - use text_color since icons are font-based
void configure_icon_text(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.text);
}

void configure_icon_primary(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.primary);
}

void configure_icon_secondary(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.secondary);
}

void configure_icon_tertiary(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.tertiary);
}

void configure_icon_info(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.info);
}

void configure_icon_success(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.success);
}

void configure_icon_warning(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.warning);
}

void configure_icon_danger(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_text_color(s, p.danger);
}

// Button styles
void configure_button(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.elevated_bg);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    apply_border(s, p, p.elevated_bg);
    lv_style_set_radius(s, p.button_radius);
    apply_shadow(s, p);
    if (p.glass) {
        helix::apply_glass(s, p, helix::ui::kGlassButtonShadow);
    }
    // Pivot must be in base style so it doesn't animate during pressed→released transition
    lv_style_set_transform_pivot_x(s, LV_PCT(50));
    lv_style_set_transform_pivot_y(s, LV_PCT(50));
}

namespace {
/// A variant style: the theme's button_style look for @p accent.
void apply_button_look(lv_style_t* s, const ThemePalette& p, lv_color_t accent,
                       bool neutral = false) {
    const helix::ButtonLook look = helix::button_look(p, accent, neutral);
    lv_style_set_bg_color(s, look.fill);
    lv_style_set_bg_opa(s, look.fill_opa);
    if (look.text) {
        lv_style_set_text_color(s, *look.text);
    }
    if (look.border) {
        lv_style_set_border_color(s, *look.border);
        lv_style_set_border_width(s, look.border_width);
        lv_style_set_border_opa(s, LV_OPA_COVER);
    }
    if (look.fill_opa == LV_OPA_TRANSP) {
        // A shadow under a transparent fill shows as a smear beside the border
        lv_style_set_shadow_opa(s, LV_OPA_0);
    }
}

/// The same variant drawn solid whatever the theme's button_style.
void apply_solid_look(lv_style_t* s, const ThemePalette& p, lv_color_t accent) {
    ThemePalette solid = p;
    solid.button_style = helix::ButtonStyle::Solid;
    apply_button_look(s, solid, accent);
}
} // namespace

void configure_button_primary(lv_style_t* s, const ThemePalette& p) {
    apply_button_look(s, p, p.primary);
}

void configure_button_secondary(lv_style_t* s, const ThemePalette& p) {
    apply_button_look(s, p, p.secondary, /*neutral=*/true);
}

void configure_button_tertiary(lv_style_t* s, const ThemePalette& p) {
    apply_button_look(s, p, p.tertiary);
}

void configure_button_danger(lv_style_t* s, const ThemePalette& p) {
    apply_button_look(s, p, p.danger);
}

void configure_button_primary_solid(lv_style_t* s, const ThemePalette& p) {
    apply_solid_look(s, p, p.primary);
}

void configure_button_secondary_solid(lv_style_t* s, const ThemePalette& p) {
    apply_solid_look(s, p, p.secondary);
}

void configure_button_tertiary_solid(lv_style_t* s, const ThemePalette& p) {
    apply_solid_look(s, p, p.tertiary);
}

void configure_button_danger_solid(lv_style_t* s, const ThemePalette& p) {
    apply_solid_look(s, p, p.danger);
}

void configure_button_success_solid(lv_style_t* s, const ThemePalette& p) {
    apply_solid_look(s, p, p.success);
}

void configure_button_warning_solid(lv_style_t* s, const ThemePalette& p) {
    apply_solid_look(s, p, p.warning);
}

void configure_button_ghost(lv_style_t* s, const ThemePalette& p) {
    (void)p;
    lv_style_set_bg_opa(s, LV_OPA_0);
    lv_style_set_border_width(s, 0);
    lv_style_set_shadow_opa(s, LV_OPA_0);
}

void configure_button_transparent(lv_style_t* s, const ThemePalette& p) {
    // Pre-blend text color at 50% over card_bg to avoid per-frame opacity blending
    lv_color_t blended = lv_color_mix(p.text, p.card_bg, LV_OPA_50);
    lv_style_set_bg_color(s, blended);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    lv_style_set_border_width(s, 0);
    lv_style_set_shadow_opa(s, LV_OPA_0);
}

void configure_button_outline(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_opa(s, LV_OPA_0);
    lv_style_set_border_color(s, p.primary);
    lv_style_set_border_width(s, 1);
    lv_style_set_border_opa(s, LV_OPA_COVER);
    lv_style_set_text_color(s, p.primary);
    // A shadow under a transparent fill shows as a smear beside the border
    lv_style_set_shadow_opa(s, LV_OPA_0);
}

void configure_button_success(lv_style_t* s, const ThemePalette& p) {
    apply_button_look(s, p, p.success);
}

void configure_button_warning(lv_style_t* s, const ThemePalette& p) {
    apply_button_look(s, p, p.warning);
}

void configure_button_disabled(lv_style_t* s, const ThemePalette& p) {
    (void)p;
    lv_style_set_opa(s, LV_OPA_50);
}

void configure_button_pressed(lv_style_t* s, const ThemePalette& p) {
    (void)p;
    helix::configure_pressed_for_tier(s, helix::PlatformCapabilities::detect().tier);
}

// Severity border styles
void configure_severity_info(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_border_color(s, p.info);
    lv_style_set_border_width(s, 2);
}

void configure_severity_success(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_border_color(s, p.success);
    lv_style_set_border_width(s, 2);
}

void configure_severity_warning(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_border_color(s, p.warning);
    lv_style_set_border_width(s, 2);
}

void configure_severity_danger(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_border_color(s, p.danger);
    lv_style_set_border_width(s, 2);
}

// Widget styles
void configure_dropdown(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.elevated_bg);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    apply_border(s, p, p.elevated_bg);
    lv_style_set_radius(s, p.border_radius);
    lv_style_set_text_color(s, p.text);
    apply_shadow(s, p);
}

void configure_checkbox(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.elevated_bg);
    lv_style_set_border_color(s, p.border);
    lv_style_set_border_width(s, 2);
    lv_style_set_radius(s, 4);
}

void configure_switch(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.border);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    lv_style_set_radius(s, LV_RADIUS_CIRCLE);
}

void configure_slider(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_bg_color(s, p.border);
    lv_style_set_bg_opa(s, LV_OPA_COVER);
    lv_style_set_radius(s, 4);
}

void configure_spinner(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_arc_color(s, p.primary);
}

void configure_arc(lv_style_t* s, const ThemePalette& p) {
    lv_style_set_arc_color(s, p.primary);
}

} // namespace style_configs
