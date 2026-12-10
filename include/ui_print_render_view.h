// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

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
 * Redraws when print_render_version moves. Visibility is the markup's: bind it
 * to print_render_ready and show the thumbnail otherwise.
 */
namespace helix::ui {

void register_print_render_view_widget();

} // namespace helix::ui
