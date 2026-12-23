// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "color_transform.h"

#include <lvgl/lvgl.h>

#include <vector>

#include "../catch_amalgamated.hpp"

// ColorTransform::select_flush_region — the slice of a flush's px_map the LUT
// walk must cover (prestonbrown/helixscreen#1592)

namespace {

lv_area_t make_area(int x1, int y1, int x2, int y2) {
    return lv_area_t{x1, y1, x2, y2};
}

// Minimal stand-in for the display's active draw buffer: the region rule only
// reads header.stride.
lv_draw_buf_t dbuf_with_stride(uint32_t stride) {
    lv_draw_buf_t db{};
    db.header.stride = stride;
    return db;
}

} // namespace

TEST_CASE("select_flush_region picks the stride and origin for the render mode",
          "[display][1592]") {
    struct Row {
        const char* name;
        lv_display_render_mode_t mode;
        lv_color_format_t format;
        uint32_t buffer_stride; // 0: no draw buffer
        lv_area_t area;
        uint32_t stride;
        int x;
        int y;
    };
    // DRM dumb buffers carry a kernel-aligned pitch above width * bpp. Direct and
    // full modes flush the whole-screen buffer, so the rect sits at its absolute
    // coordinates; partial mode flushes from the buffer's origin.
    const Row rows[] = {
        {"direct",
         LV_DISPLAY_RENDER_MODE_DIRECT,
         LV_COLOR_FORMAT_XRGB8888,
         832,
         {40, 20, 69, 39},
         832,
         40,
         20},
        {"full",
         LV_DISPLAY_RENDER_MODE_FULL,
         LV_COLOR_FORMAT_RGB565,
         192,
         {5, 7, 44, 30},
         192,
         5,
         7},
        {"partial",
         LV_DISPLAY_RENDER_MODE_PARTIAL,
         LV_COLOR_FORMAT_RGB565,
         64,
         {40, 20, 69, 39},
         64,
         0,
         0},
        {"no buffer",
         LV_DISPLAY_RENDER_MODE_PARTIAL,
         LV_COLOR_FORMAT_XRGB8888,
         0,
         {10, 4, 49, 23},
         160,
         0,
         0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        lv_draw_buf_t dbuf = dbuf_with_stride(row.buffer_stride);
        const auto reg = helix::ColorTransform::select_flush_region(
            row.buffer_stride ? &dbuf : nullptr, row.area, row.format, row.mode);
        CHECK(reg.stride_bytes == row.stride);
        CHECK(reg.x == row.x);
        CHECK(reg.y == row.y);
    }
}

TEST_CASE("region + apply_area transform the dirty rect, not the buffer origin",
          "[display][1592]") {
    // A 100x60 XRGB8888 buffer at a kernel-style 832-byte pitch, filled with
    // mid gray. Warmth +40 lifts R and cuts B, so a transformed pixel is
    // distinguishable from an untouched one channel-wise.
    constexpr int W = 100;
    constexpr int H = 60;
    constexpr uint32_t kStride = 832;
    std::vector<uint8_t> buf(static_cast<size_t>(kStride) * H, 0);
    for (int y = 0; y < H; ++y) {
        for (int x = 0; x < W; ++x) {
            uint8_t* px = &buf[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4];
            px[0] = px[1] = px[2] = 0x80; // B = G = R mid gray (BGRA in memory)
            px[3] = 0xFF;
        }
    }

    helix::ColorTransform ct;
    ct.set(1.0f, 40, 0); // warmth only
    REQUIRE_FALSE(ct.is_identity());

    const lv_area_t area = make_area(40, 20, 69, 39);
    lv_draw_buf_t dbuf = dbuf_with_stride(kStride);
    const auto reg = helix::ColorTransform::select_flush_region(
        &dbuf, area, LV_COLOR_FORMAT_XRGB8888, LV_DISPLAY_RENDER_MODE_DIRECT);

    ct.apply_area(buf.data(), static_cast<int>(reg.stride_bytes), reg.x, reg.y,
                  lv_area_get_width(&area), lv_area_get_height(&area), LV_COLOR_FORMAT_XRGB8888);

    const auto r_at = [&](int x, int y) {
        return buf[static_cast<size_t>(y) * kStride + static_cast<size_t>(x) * 4 + 2];
    };
    // Inside the dirty rect, including its far corner: warm transform applied.
    REQUIRE(r_at(40, 20) > 0x80);
    REQUIRE(r_at(69, 39) > 0x80);
    // Outside: untouched — including the origin a width-derived, origin-anchored
    // walk would have recoloured instead.
    REQUIRE(r_at(0, 0) == 0x80);
    REQUIRE(r_at(99, 59) == 0x80);
}
