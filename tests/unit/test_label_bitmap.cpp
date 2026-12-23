// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "label_bitmap.h"

#include <utility>

#include "../catch_amalgamated.hpp"

using helix::LabelBitmap;

TEST_CASE("LabelBitmap stores a pixel in the right bit and ignores writes outside", "[label]") {
    struct Width {
        int pixels, bytes;
    };
    for (const Width w :
         {Width{1, 1}, Width{8, 1}, Width{9, 2}, Width{16, 2}, Width{17, 3}, Width{306, 39}}) {
        CAPTURE(w.pixels);
        CHECK(LabelBitmap::create(w.pixels, 1).row_byte_width() == w.bytes);
    }

    auto bmp = LabelBitmap::create(32, 16);
    REQUIRE(bmp.width() == 32);
    REQUIRE(bmp.height() == 16);
    REQUIRE_FALSE(bmp.empty());
    const auto black_pixels = [&bmp] {
        int n = 0;
        for (int y = 0; y < bmp.height(); ++y)
            for (int x = 0; x < bmp.width(); ++x)
                n += bmp.get_pixel(x, y) ? 1 : 0;
        return n;
    };
    CHECK(black_pixels() == 0);

    // Packing is MSB-first: pixel 0 is bit 7 of byte 0, pixel 8 bit 7 of byte 1.
    bmp.set_pixel(0, 0, true);
    CHECK(bmp.row_data(0)[0] == 0x80);
    bmp.set_pixel(7, 0, true);
    CHECK(bmp.row_data(0)[0] == 0x81);
    bmp.set_pixel(8, 0, true);
    CHECK(bmp.row_data(0)[1] == 0x80);
    bmp.set_pixel(31, 15, true);
    CHECK(bmp.get_pixel(31, 15));
    CHECK(black_pixels() == 4);
    bmp.set_pixel(31, 15, false);
    CHECK_FALSE(bmp.get_pixel(31, 15));

    const std::pair<int, int> outside[] = {{-1, 0}, {0, -1}, {32, 0}, {0, 16}};
    for (const auto& p : outside) {
        CAPTURE(p.first, p.second);
        bmp.set_pixel(p.first, p.second, true);
        CHECK_FALSE(bmp.get_pixel(p.first, p.second));
    }
    CHECK(black_pixels() == 3);

    bmp.fill(true);
    CHECK(black_pixels() == 32 * 16);
    bmp.fill(false);
    CHECK(black_pixels() == 0);
}
