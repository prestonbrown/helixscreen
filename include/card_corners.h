// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

/**
 * @file card_corners.h
 * @brief The theme's `card_corners: "crossed"`: a card's outline drawn like drafted lines
 *
 * At each corner both border lines brighten and run a few px past each other. The part
 * outside the card needs a gap between cards and square corners to read well.
 */

namespace helix::ui {

/// Let @p card follow the theme's card_corners, now and after every theme change. Safe to
/// repeat on a recycled card. The part past the card shows only where no parent clips it:
/// a container that hugs its cards sets overflow_visible, and this gives it the room.
void card_corners_attach(lv_obj_t* card);

} // namespace helix::ui
