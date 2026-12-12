// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file render_scale.h
 * @brief The render scale: LVGL draws a logical canvas the native panel size
 *        divided by a scale, and the display driver upscales it on the way out.
 *
 * Android's SDL driver (patches/lvgl_sdl_window.patch) and the Linux fbdev and
 * DRM dumb-buffer drivers (patches/lvgl-fbdev-render-scale.patch,
 * patches/lvgl-drm-render-scale.patch) call the C functions below through their
 * own extern declarations. They are pure, so the desktop unit tests exercise the
 * rule and the pixel copy that ship on a device.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/// Android's layout scale, how many native pixels one authored pixel spans, for a
/// native surface `native_w` pixels wide on a panel reporting `ddpi`
/// (SDL_GetDisplayDPI; 0 or negative means unknown). The SDL driver draws at the
/// native size, so the UI scale draws this at native sharpness.
///
/// The scale is the smallest of 1, 1.5, 2, 3, 4 that is at least the density's
/// minimum and keeps the logical width at most 1920:
///  - ddpi <= 225: minimum 1 (printer-class panels, e.g. an Echo Show 5)
///  - 225 < ddpi <= 260: minimum 1.5 (Android's hdpi bucket, 10" 1920x1200 tablets)
///  - otherwise (phones, unknown): minimum 2
/// A width that no candidate brings to 1920 or less gets the largest candidate.
float helix_render_scale_for_density(int native_w, float ddpi);

#ifdef __cplusplus
}
namespace helix {
/// Android's layout scale for a native surface `native_w` x `native_h`: judged on
/// the long side, so turning the device does not change how large the UI reads.
/// 1 when either size is unknown (0 or less).
float android_layout_scale(int native_w, int native_h, float ddpi);
} // namespace helix
extern "C" {
#endif

/// One axis of the logical canvas: `native / scale`, rounded to the nearest pixel.
int helix_render_logical_size(int native, float scale);

/// The safe-area insets of a native surface, in native pixels: the strips the
/// notch, Dynamic Island, status area and home indicator keep for the system.
typedef struct {
    int left;
    int top;
    int right;
    int bottom;
} helix_render_insets_t;

/// Where the iOS app draws: a logical canvas, and the native rectangle SDL
/// presents it in.
typedef struct {
    float scale;       ///< native pixels per logical pixel
    int32_t logical_w; ///< LVGL's canvas
    int32_t logical_h;
    int32_t x; ///< the native rectangle the canvas fills, inside the safe area
    int32_t y;
    int32_t w;
    int32_t h;
} helix_render_placement_t;

/// The iOS canvas for a native surface `native_w` x `native_h` with `insets`, on
/// a panel of `hdpi` pixels per inch:
///  - the scale is helix_render_scale_for_density() of the long side, so turning
///    the device keeps it
///  - the canvas fits inside the safe area at that scale, centred in it
///  - insets that leave no safe area are ignored
helix_render_placement_t helix_render_safe_placement(int native_w, int native_h,
                                                     helix_render_insets_t insets, float hdpi);

/// An inclusive rectangle, LVGL's lv_area_t layout.
typedef struct {
    int32_t x1;
    int32_t y1;
    int32_t x2;
    int32_t y2;
} helix_render_rect_t;

/// One flushed area, copied to the native framebuffer rotated and upscaled in a
/// single pass. Nearest neighbour: each native pixel takes the logical pixel under
/// its centre.
typedef struct {
    const uint8_t* src;       ///< pixel (area.x1, area.y1) of the rendered area
    int32_t src_stride;       ///< bytes from one row of the area to the next
    helix_render_rect_t area; ///< the area, display (rotated, logical) coordinates
    int quarter_turns;        ///< lv_display_rotation_t
    int32_t logical_w;        ///< panel logical size, unrotated (the display's hor_res)
    int32_t logical_h;        ///< ... and ver_res
    int32_t native_w;         ///< panel native size, unrotated
    int32_t native_h;
    uint8_t* dst;         ///< native pixel (0, 0) of the visible framebuffer
    int32_t dst_stride;   ///< bytes per native row
    uint32_t px_size;     ///< bytes per pixel, the same on both sides: 2, 3 or 4
    bool swap_rb;         ///< write blue where red was (BGR framebuffers)
    int32_t* col_scratch; ///< room for native_w entries; the blit's column table
} helix_render_blit_t;

/// Copies `b->area` to the native rectangle it covers and returns that rectangle
/// (x2 < x1 when the area covers no native pixel).
helix_render_rect_t helix_render_blit(const helix_render_blit_t* b);

#ifdef __cplusplus
}

namespace helix {

/// The logical pixel a native pixel shows, nearest neighbour by pixel centres:
/// floor((native + 0.5) * logical_len / native_len). Always in [0, logical_len).
int32_t render_native_to_logical(int32_t native, int32_t native_len, int32_t logical_len);

/// The first native pixel that shows logical pixel `logical`; `logical_len` maps
/// to `native_len`. Logical pixels [a, b] cover native [start(a), start(b + 1)), so
/// neighbouring areas tile the panel with no gap and no overlap.
int32_t render_native_start(int32_t logical, int32_t logical_len, int32_t native_len);

/// Turns an area in display coordinates into panel coordinates, as
/// lv_display_rotate_area() does for a panel `panel_w` x `panel_h` (unrotated).
/// `quarter_turns` is lv_display_rotation_t (0 to 3).
void render_rotate_area(helix_render_rect_t* area, int quarter_turns, int32_t panel_w,
                        int32_t panel_h);

/// One axis of the panel the touch calibration wrapper works in. With a render
/// scale applied it is the display LVGL lays out on (`display_extent`), which
/// lv_evdev scales touch into; without one it is `requested_extent`, the size
/// create_display() was asked for, so an unscaled display's touch path is unchanged.
inline int touch_panel_extent(bool scaled, int display_extent, int requested_extent) {
    return scaled ? display_extent : requested_extent;
}

/// Percent values the render-scale setting accepts besides 0 (automatic).
inline constexpr int kRenderScalePercentMin = 100;
inline constexpr int kRenderScalePercentMax = 400;

/// The Linux render scale. `env_value` is HELIX_RENDER_SCALE (null when unset), a
/// percent or a factor ("150" or "1.5"); a value that parses to a scale from 1 to 4
/// wins. Otherwise `setting_percent` (/display/render_scale) between
/// kRenderScalePercentMin and kRenderScalePercentMax applies, and anything else is
/// automatic: 1, since Linux panels report no DPI worth trusting.
float resolve_linux_render_scale(const char* env_value, int setting_percent);

} // namespace helix
#endif
