// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "lvgl/lvgl.h"

#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::ui {

/// Fill @p grid with one tappable glyph cell per entry of @p icons, then, when a
/// custom icon provider is set, a "Your icons" heading and one cell per custom icon.
/// The cell naming @p selected is outlined. A tap calls @p on_pick with the icon name;
/// the caller owns what happens next, including calling refresh_icon_grid(). The
/// callback must not outlive the grid's owner: it dies with the grid.
void populate_icon_grid(lv_obj_t* grid, const char* const* icons, size_t count,
                        std::string_view selected, std::function<void(const char*)> on_pick);

/// The icon sources every picker offers after its own list (the user's icons), asked
/// each time a grid fills. An empty function, the default, leaves the section out.
void set_custom_icon_provider(std::function<std::vector<std::string>()> provider);

/// Move the selection outline to the cell naming @p selected.
void refresh_icon_grid(lv_obj_t* grid, std::string_view selected);

} // namespace helix::ui
