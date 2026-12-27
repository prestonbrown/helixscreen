// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

struct ThemePalette;

/**
 * @file theme_paper.h
 * @brief The `background_style: "paper"` surface: screen_bg with the look of drafting paper
 *
 * One small seamless tile is computed from the palette's screen_bg and repeated behind
 * the cards, so it suits any theme and ships no image. It averages out to screen_bg, which
 * keeps text contrast what the palette says it is. The tile is opaque and in the display's
 * own color format: drawing it is a copy, not a blend. Main thread only.
 */

namespace helix {

/// The Paper role: the tile as a repeated background image, or nothing for a plain theme.
void configure_paper(lv_style_t* style, const ThemePalette& palette);

/// Put the Paper role on @p obj, once however often it is called.
void theme_paper_attach(lv_obj_t* obj);

/// theme_paper_attach() for an object filled with the palette's screen_bg; one on any
/// other surface is left alone.
void theme_paper_attach_if_ground(lv_obj_t* obj);

} // namespace helix
