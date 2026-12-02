// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file android_render_scale.h
 * @brief The Android render-scale rule: how far the native surface is divided
 *        down to get LVGL's logical canvas.
 *
 * The LVGL SDL driver patch (patches/lvgl_sdl_window.patch) calls these two
 * functions through its own extern declarations. They are pure, so the desktop
 * unit tests exercise the rule that ships on a tablet.
 */

#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/// Scale for a native surface `native_w` pixels wide on a panel reporting `ddpi`
/// (SDL_GetDisplayDPI; 0 or negative means unknown).
///
/// The scale is the smallest of 1, 1.5, 2, 3, 4 that is at least the density's
/// minimum and keeps the logical width under 1920:
///  - ddpi <= 225: minimum 1 (printer-class panels, e.g. an Echo Show 5)
///  - 225 < ddpi <= 260: minimum 1.5 (Android's hdpi bucket, 10" 1920x1200 tablets)
///  - otherwise (phones, unknown): minimum 2
/// A width that no candidate brings under 1920 gets the largest candidate.
float helix_android_render_scale(int native_w, float ddpi);

/// One axis of the logical canvas: `native / scale`, rounded to the nearest pixel.
int helix_android_logical_size(int native, float scale);

#ifdef __cplusplus
}
#endif
