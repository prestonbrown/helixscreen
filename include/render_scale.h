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
/// (SDL_GetDisplayDPI; 0 or negative means unknown). helix::android_render_scale()
/// splits it between the render scale and the UI scale.
///
/// The scale is the smallest of 1, 1.5, 2, 3, 4 that is at least the density's
/// minimum and keeps the logical width under 1920:
///  - ddpi <= 225: minimum 1 (printer-class panels, e.g. an Echo Show 5)
///  - 225 < ddpi <= 260: minimum 1.5 (Android's hdpi bucket, 10" 1920x1200 tablets)
///  - otherwise (phones, unknown): minimum 2
/// A width that no candidate brings under 1920 gets the largest candidate.
float helix_render_scale_for_density(int native_w, float ddpi);

/// One axis of the logical canvas: `native / scale`, rounded to the nearest pixel.
int helix_render_logical_size(int native, float scale);

/// Android's render scale for the SDL driver: helix::android_render_scale() with
/// the setting helix::set_android_render_scale_setting() stored, automatic until
/// it is called.
float helix_android_render_scale(int native_w, int native_h, float ddpi);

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

/// The UI scale's ceiling (DisplayMetrics::kMaxScale, which asserts they match):
/// the most of Android's layout scale the UI scale can draw at native sharpness.
inline constexpr float kAndroidUiScaleMax = 2.0f;

/// Android's render scale: how much the SDL driver upscales what LVGL draws.
/// helix_render_scale_for_density() is the layout scale, how large the UI reads;
/// the part the render scale does not cover is drawn by the UI scale instead, at
/// native sharpness (android_ui_scale_factor()).
///
/// `setting_percent` is /display/render_scale: from kRenderScalePercentMin to
/// kRenderScalePercentMax it wins, anything else is automatic. Automatic renders
/// at the native size while the UI scale covers the layout scale (up to
/// kAndroidUiScaleMax) and the canvas stays within 1920x1080 pixels, and otherwise
/// takes the smallest of 1.5, 2, 3, 4 that fits both, never above the layout scale.
float android_render_scale(int native_w, int native_h, float ddpi, int setting_percent);

/// Stores /display/render_scale for the SDL driver, before the display is created.
void set_android_render_scale_setting(int setting_percent);

/// The UI scale factor Android's layout scale leaves over once `render_scale` is
/// applied: layout scale / render scale, never below 1.
float android_ui_scale_factor(int native_w, float ddpi, float render_scale);

/// The Linux render scale. `env_value` is HELIX_RENDER_SCALE (null when unset), a
/// percent or a factor ("150" or "1.5"); a value that parses to a scale from 1 to 4
/// wins. Otherwise `setting_percent` (/display/render_scale) between
/// kRenderScalePercentMin and kRenderScalePercentMax applies, and anything else is
/// automatic: 1, since Linux panels report no DPI worth trusting.
float resolve_linux_render_scale(const char* env_value, int setting_percent);

} // namespace helix
#endif
