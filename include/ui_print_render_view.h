// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

#include <cstdint>

/**
 * @file ui_print_render_view.h
 * @brief <print_render_view>: the running print's live 2D render, scaled to fit.
 *
 *   <print_render_view width="100%" flex_grow="1">
 *     <bind_flag_if_eq subject="print_render_ready" flag="hidden" ref_value="0"/>
 *   </print_render_view>
 *
 * Draws ActivePrintRender's frame (the Print Status viewer's 2D render) into its
 * content box at each draw, contain-fit, and draws nothing when there is none.
 * Behind it, over the whole view, its own preview gradient: built at its size
 * while print_render_ready is set, rebuilt on a resize or a theme change and
 * freed when the render goes, always outside a draw.
 * Redraws when print_render_version moves. Visibility is the markup's: bind it
 * to print_render_ready and show the thumbnail otherwise.
 */
namespace helix::ui {

void register_print_render_view_widget();

/// The view's backdrop buffer, or nullptr while it has none.
const lv_draw_buf_t* print_render_view_backdrop(lv_obj_t* view);

/// Backdrop buffers built by every view so far.
uint32_t print_render_view_backdrop_builds();

} // namespace helix::ui
