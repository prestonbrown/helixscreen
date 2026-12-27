// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl.h"

#include <cstdint>

namespace helix {

// Color palette shared by every temperature graph and its consumers.

static constexpr int kTempGraphPaletteSize = 8;

/// Series color at @p index, wrapping the palette: nozzle red, bed cyan,
/// chamber green, then 5 more, as the theme draws them (temp_series_<n> in
/// globals.xml, a dark and a light set).
///
/// Series colors have tokens of their own rather than semantic theme slots.
/// They encode *which sensor a line belongs to*, so they have to stay mutually
/// distinguishable; semantic slots cannot promise that, and on Nord's light
/// palette primary, info and focus are all #5E81AC, which would draw three
/// series in one color. Each set is distinct within itself, and the light set
/// is darker so it reads on the light theme's pale cards.
///
/// A theme may set the first three itself (temp_nozzle, temp_bed, temp_chamber in its
/// palette); the tokens are the stock colors. Anything needing a series color asks
/// here rather than repeating a literal.
lv_color_t temp_graph_series_color(int index);

/// The palette index of @p color in either stock set or the active theme's, or -1. A series color
/// persisted under one theme maps back to its slot under the other.
int temp_graph_series_index(lv_color_t color);

/// The STOCK series color at @p index as 0xRRGGBB, wrapping the palette: the form to
/// save, since it maps back to its slot under every theme. Draw with
/// temp_graph_series_color().
///
/// Sensor config is persisted as JSON ints, so the lv_color_t -> hex
/// conversion lives here instead of being re-inlined at each call site.
uint32_t temp_graph_series_hex(int index);

/// @p color as the active theme draws it: a palette color from either theme's
/// set becomes its slot's color now, any other color stays as it is. A series
/// keeps its slot across a theme change, and a color saved under one theme
/// draws in the other's set.
lv_color_t temp_graph_series_color_for_theme(lv_color_t color);

} // namespace helix
