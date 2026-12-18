// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The theme's button_style: how the accent button variants are filled, bordered
// and lettered.

#include "theme_manager.h"

namespace {

/// How much of the accent a tinted fill mixes into the card: enough to read as
/// the accent's colour on a dark card, less on a light one, where a wash shows sooner.
constexpr lv_opa_t kTintDark = 56;  // ~22%
constexpr lv_opa_t kTintLight = 36; // ~14%

/// An outline button's border width, in px.
constexpr int kOutlineBorderWidth = 2;

} // namespace

helix::ButtonLook helix::button_look(const ThemePalette& p, lv_color_t accent, bool neutral) {
    ButtonLook look;
    switch (p.button_style) {
    case ButtonStyle::Solid:
        look.fill = accent;
        break;
    case ButtonStyle::Tonal:
        look.fill = p.elevated_bg;
        look.text = neutral ? p.text : readable_accent_text(accent, p.elevated_bg, p.dark);
        break;
    case ButtonStyle::Tinted:
        look.fill = neutral ? p.elevated_bg
                            : lv_color_mix(accent, p.card_bg, p.dark ? kTintDark : kTintLight);
        look.text = neutral ? p.text : readable_accent_text(accent, look.fill, p.dark);
        break;
    case ButtonStyle::Outline: {
        look.fill = p.card_bg;
        look.fill_opa = LV_OPA_TRANSP;
        const lv_color_t ink = neutral ? p.text : readable_accent_text(accent, p.card_bg, p.dark);
        look.text = ink;
        look.border = neutral ? p.text_subtle : ink;
        look.border_width = kOutlineBorderWidth;
        break;
    }
    }
    return look;
}
