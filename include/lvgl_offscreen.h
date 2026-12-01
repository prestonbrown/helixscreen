// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <lvgl/lvgl.h>

#include <functional>

namespace helix::ui {

/// Dispatches every draw task @p layer holds on @p display, waits until each has landed in its
/// buffer, and has a GPU draw unit read its result back there. The body of
/// lv_canvas_finish_layer() without its invalidation: a caller that draws outside the render
/// pass owns what, if anything, it invalidates.
void drain_layer(lv_layer_t* layer, lv_display_t* display);

/// Paints into @p area of @p layer, whose top-left is the buffer's (0, 0).
using OffscreenPaint = std::function<void(lv_layer_t* layer, const lv_area_t& area)>;

/// Paints @p paint into @p buf (ARGB8888, cleared by the caller) and waits for it to land.
/// Main thread only, outside the display's render pass: a nested dispatch is legal only there.
void paint_offscreen(lv_draw_buf_t* buf, const OffscreenPaint& paint);

} // namespace helix::ui
