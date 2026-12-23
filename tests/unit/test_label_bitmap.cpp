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

TEST_CASE("LabelBitmap::blit places the source and clips it at every edge", "[label]") {
    struct Row {
        int at;          ///< blit position, both axes
        int first, last; ///< the black square it leaves in a 10x10 destination
    };
    auto src = LabelBitmap::create(5, 5);
    src.fill(true);
    for (const Row row : {Row{3, 3, 7}, Row{7, 7, 9}, Row{-3, 0, 1}}) {
        CAPTURE(row.at);
        auto dst = LabelBitmap::create(10, 10);
        dst.blit(src, row.at, row.at);
        for (int y = 0; y < 10; ++y) {
            for (int x = 0; x < 10; ++x) {
                CAPTURE(x, y);
                const bool inside =
                    x >= row.first && x <= row.last && y >= row.first && y <= row.last;
                if (dst.get_pixel(x, y) != inside)
                    CHECK(dst.get_pixel(x, y) == inside);
            }
        }
    }
}

TEST_CASE("generate_qr_bitmap handles empty input", "[label]") {
    auto qr = helix::generate_qr_bitmap("", 200);
    REQUIRE(qr.empty());
}
