// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file render_theme.h
 * @brief Theme colors and fonts for the renderers, without a dependency on the UI layer.
 *
 * Renderers ask for a theme color token by name ("text", "card_bg",
 * "filament_metal") and for a face by name ("noto_sans_14"). The UI theme
 * installs the lookups that answer, so a renderer sees whatever the active
 * theme, dark mode and UI scale say at the moment it asks.
 */

#include "lvgl/lvgl.h"

namespace helix::render_theme {

/// Resolves a theme color token name to a color.
using ColorSource = lv_color_t (*)(const char* token);

/// Install the lookup color() answers through. nullptr removes it.
void set_color_source(ColorSource source);

/// The active theme's color for `token`, or black when no source is installed.
lv_color_t color(const char* token);

/// Resolves a face name to the font drawn for it, or nullptr when unknown.
using FontSource = const lv_font_t* (*)(const char* face, const lv_font_t* fallback);

/// Install the lookup font() answers through. nullptr removes it.
void set_font_source(FontSource source);

/// The face @p face is drawn with at the UI scale, or @p fallback when no
/// source is installed or the face is unknown.
const lv_font_t* font(const char* face, const lv_font_t* fallback);

} // namespace helix::render_theme
