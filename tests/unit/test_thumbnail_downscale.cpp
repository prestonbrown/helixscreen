// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "thumbnail_downscale.h"

#include <cstring>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ThumbnailDims;

namespace {

std::vector<uint8_t> solid(int w, int h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4);
    for (size_t i = 0; i < px.size(); i += 4) {
        px[i] = r;
        px[i + 1] = g;
        px[i + 2] = b;
        px[i + 3] = a;
    }
    return px;
}

uint16_t color_at(const std::vector<uint8_t>& out, ThumbnailDims d, int x, int y) {
    uint16_t c;
    std::memcpy(&c, out.data() + (static_cast<size_t>(y) * d.w + x) * 2, 2);
    return c;
}

uint8_t alpha_at(const std::vector<uint8_t>& out, ThumbnailDims d, int x, int y) {
    return out[static_cast<size_t>(d.w) * d.h * 2 + static_cast<size_t>(y) * d.w + x];
}

} // namespace

TEST_CASE("fit_thumbnail keeps aspect inside the box and never upscales",
          "[thumbnail][downscale]") {
    // The print-status thumbnail box at 800x480.
    constexpr int kBoxW = 377;
    constexpr int kBoxH = 260;
    const ThumbnailDims square = helix::fit_thumbnail(300, 300, kBoxW, kBoxH);
    CHECK(square.w == 260);
    CHECK(square.h == 260);
    // 16:9 fills the box's width rather than shrinking to fit a 260 square.
    const ThumbnailDims wide = helix::fit_thumbnail(640, 360, kBoxW, kBoxH);
    CHECK(wide.w == 377);
    CHECK(wide.h == 212);
    const ThumbnailDims very_wide = helix::fit_thumbnail(1000, 500, kBoxW, kBoxH);
    CHECK(very_wide.w == 377);
    CHECK(very_wide.h == 188);
    // Taller than the box's ratio: height binds.
    const ThumbnailDims tall = helix::fit_thumbnail(200, 400, kBoxW, kBoxH);
    CHECK(tall.w == 130);
    CHECK(tall.h == 260);
    // Already inside the box: kept as is.
    const ThumbnailDims small = helix::fit_thumbnail(320, 180, kBoxW, kBoxH);
    CHECK(small.w == 320);
    CHECK(small.h == 180);
    CHECK(helix::fit_thumbnail(1000, 1, kBoxW, kBoxH).h == 1);
    CHECK(helix::fit_thumbnail(0, 300, kBoxW, kBoxH).w == 0);
    CHECK(helix::rgb565a8_size({260, 260}) == 202800);
    CHECK(helix::rgb565a8_size({kBoxW, kBoxH}) == 294060);
}

TEST_CASE("downscale packs RGB565 and alpha, averaging each box by alpha",
          "[thumbnail][downscale]") {
    struct Row {
        const char* name;
        int src_w, src_h;
        std::vector<uint8_t> src;
        ThumbnailDims out;
        std::vector<uint16_t> colors; ///< empty: not asserted
        uint8_t alpha;
    };
    // Left half black, right half white.
    std::vector<uint8_t> halves;
    for (int i = 0; i < 4 * 2; ++i) {
        const uint8_t v = i % 4 < 2 ? 0 : 255;
        halves.insert(halves.end(), {v, v, v, 255});
    }
    const Row rows[] = {
        {"red", 4, 4, solid(4, 4, 255, 0, 0, 255), {2, 2}, {0xF800, 0xF800, 0xF800, 0xF800}, 255},
        {"green", 2, 2, solid(2, 2, 0, 255, 0, 255), {2, 2}, {0x07E0, 0x07E0, 0x07E0, 0x07E0}, 255},
        {"blue, half alpha", 2, 2, solid(2, 2, 0, 0, 255, 128), {1, 1}, {0x001F}, 128},
        // Color stays white rather than graying toward the transparent neighbor.
        {"white beside clear", 2, 1, {255, 255, 255, 255, 0, 0, 0, 0}, {1, 1}, {0xFFFF}, 127},
        {"fully clear", 2, 1, {10, 20, 30, 0, 40, 50, 60, 0}, {1, 1}, {}, 0},
        {"each pixel reads its own box", 4, 2, halves, {2, 1}, {0x0000, 0xFFFF}, 255},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::vector<uint8_t> out(helix::rgb565a8_size(row.out), 0xAA);
        helix::downscale_rgba_to_rgb565a8(row.src.data(), row.src_w, row.src_h, row.out,
                                          out.data());
        for (int y = 0; y < row.out.h; ++y) {
            for (int x = 0; x < row.out.w; ++x) {
                if (!row.colors.empty()) {
                    CHECK(color_at(out, row.out, x, y) ==
                          row.colors[static_cast<size_t>(y * row.out.w + x)]);
                }
                CHECK(alpha_at(out, row.out, x, y) == row.alpha);
            }
        }
    }
}
