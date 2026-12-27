// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace helix {

/**
 * @brief Show startup splash screen with HelixScreen logo
 *
 * Displays a centered, scaled logo, fading it in when @p use_fade is set.
 * Blocks for the splash duration (2 seconds by default).
 * Must be called after LVGL and theme initialization.
 *
 * @param screen_width Display width in pixels (for logo scaling)
 * @param screen_height Display height in pixels (for logo scaling)
 * @param use_fade Fade the logo in; see helix::splash_should_fade()
 */
void show_splash_screen(int screen_width, int screen_height, bool use_fade);

} // namespace helix
