// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "lvgl/lvgl.h"

#include <cstdint>

namespace helix::ui {

/// Whether a modal backdrop is a live dim layer rather than a blurred picture.
/// A picture freezes whatever the dialog covers (temperatures, position) for as
/// long as it stays open and holds a full frame, which a 16-bit build cannot
/// spare: true on every 16-bit build (CC1, AD5M, K1, Creator 5, ESP32), whatever
/// format its framebuffer runs, and on any display that renders RGB565.
bool backdrop_uses_dim_layer(int build_color_depth, lv_color_format_t display_format);

/// Returns an lv_image widget containing a blurred snapshot of the current
/// screen, or nullptr where blur is not used: where backdrop_uses_dim_layer()
/// says so, the caller's dim layer keeps what the dialog covers live and holds
/// no frame; or once blur is permanently disabled. A failed snapshot or allocation disables it for
/// the rest of the app lifecycle (circuit breaker pattern).
///
/// @param parent  Parent object for the image widget
/// @param dim_opacity  Opacity of the dark tint overlay (0-255)
/// @return Image widget with blurred backdrop, or nullptr (caller should fall back)
lv_obj_t* create_blurred_backdrop(lv_obj_t* parent, lv_opa_t dim_opacity);

/// Re-take the picture of a blurred backdrop into the buffer it already owns. It
/// takes a full-size shot to blur down, freed before returning, so it holds one
/// full frame at most. Returns false, leaving the old pixels, for a dim layer (it
/// is translucent over the live screen and never stale), once blur is off, or
/// when the shot fails. A failed re-take does not trip the blur circuit breaker;
/// a failed create does.
bool retake_backdrop(lv_obj_t* backdrop, lv_opa_t dim_opacity);

/// Full-size, clickable, translucent black rectangle. Costs no pixel buffer, but
/// LVGL blends whatever redraws beneath it every frame.
lv_obj_t* create_dim_layer(lv_obj_t* parent, lv_opa_t dim_opacity);

/// Free cached GPU resources (shaders, FBOs, textures).
/// Also resets the circuit breaker, allowing blur to be retried.
/// Call on shutdown or display resize.
void backdrop_blur_cleanup();

// ---- Internal helpers exposed for testing ----

namespace detail {

/// Box blur a single-channel or multi-channel ARGB8888 buffer in-place.
/// @param data     Pixel buffer (ARGB8888 format, 4 bytes per pixel)
/// @param width    Image width in pixels
/// @param height   Image height in pixels
/// @param iterations  Number of box blur passes (3 ≈ Gaussian σ≈2.5)
void box_blur_argb8888(uint8_t* data, int width, int height, int iterations = 3);

/// Downscale an ARGB8888 buffer by 2x using 2x2 averaging.
/// Caller must allocate dst with (width/2) * (height/2) * 4 bytes.
/// @param src       Source pixel buffer
/// @param dst       Destination pixel buffer (half dimensions)
/// @param src_width  Source width (must be even)
/// @param src_height Source height (must be even)
void downscale_2x_argb8888(const uint8_t* src, uint8_t* dst, int src_width, int src_height,
                           int src_stride);

/// Darken ARGB8888 pixels in-place.  Each RGB channel is multiplied by
/// (255 - dim_opacity) / 255.  Alpha channel is set to 255 (fully opaque).
/// This replicates the visual effect of a black overlay with the given opacity
/// but costs zero per-frame blending.
void darken_argb8888_inplace(uint8_t* data, int width, int height, int stride,
                             lv_opa_t dim_opacity);

/// Reset the circuit breaker (for testing only).
void reset_circuit_breaker();

/// Check if blur is permanently disabled.
bool is_blur_disabled();

} // namespace detail
} // namespace helix::ui
