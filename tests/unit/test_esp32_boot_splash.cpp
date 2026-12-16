// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/boot_splash_compose.h.
//                 That is production firmware code; this gate only scans include/ and src/,
//                 so a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_boot_splash.cpp
 * @brief The K-Touch boot splash: the committed PNG decodes through the firmware's PNG
 *        decoder to the pixels a reference decoder reads, and lands centred on the
 *        background.
 */

#include "firmware/helixscreen-esp32/components/helixapp/boot_splash_compose.h"
#include "stb_image.h"
#include "thumbnail_png_stream.h"
#include "tinfl_inflate.h"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

constexpr uint16_t kBg = 0x10A2;
constexpr const char* kSplashPath =
    "firmware/helixscreen-esp32/components/helixapp/boot_splash.png";

uint16_t rgb565(const uint8_t* p) {
    return static_cast<uint16_t>(((p[0] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[2] >> 3));
}

// An image whose every pixel encodes its own position, so it reads back out of the frame.
std::vector<uint16_t> coordinate_image(uint32_t w, uint32_t h) {
    std::vector<uint16_t> img(w * h);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            img[y * w + x] = static_cast<uint16_t>((y << 8) | x);
        }
    }
    return img;
}

uint16_t expected_pixel(uint32_t x, uint32_t y) {
    return static_cast<uint16_t>((y << 8) | x);
}

} // namespace

TEST_CASE("the committed splash decodes through the firmware decoder to the reference pixels",
          "[esp32][boot_splash]") {
    std::ifstream f(kSplashPath, std::ios::binary);
    REQUIRE(f.good());
    const std::vector<uint8_t> png((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());

    int w = 0, h = 0, n = 0;
    uint8_t* ref = stbi_load_from_memory(png.data(), static_cast<int>(png.size()), &w, &h, &n, 3);
    REQUIRE(ref);

    // The panel's size as the box, as boot_splash_draw passes it.
    const helix::DecodedThumbnail got =
        helix::decode_png_thumbnail<helix::TinflInflate<true>>(png.data(), png.size(), 800, 480);
    REQUIRE(got.failure == helix::ThumbnailDecodeFailure::None);
    REQUIRE(got.dims.w == w);
    REQUIRE(got.dims.h == h);

    const auto* colour = reinterpret_cast<const uint16_t*>(got.pixels);
    size_t mismatches = 0;
    for (int i = 0; i < w * h; i++) {
        mismatches += colour[i] != rgb565(ref + static_cast<size_t>(i) * 3);
    }
    CHECK(mismatches == 0);
    CHECK(colour[0] == kBg);
    stbi_image_free(ref);
    helix::TinflInflate<true>::free(got.pixels);
}

TEST_CASE("the logo sits centred on the background", "[esp32][boot_splash]") {
    const uint32_t fw = 20, fh = 12, iw = 6, ih = 4;
    std::vector<uint16_t> frame(fw * fh, 0xFFFF);
    const std::vector<uint16_t> img = coordinate_image(iw, ih);
    boot_splash_compose(frame.data(), fw, fh, kBg, img.data(), iw, ih);

    const uint32_t x0 = (fw - iw) / 2, y0 = (fh - ih) / 2;
    for (uint32_t y = 0; y < fh; y++) {
        for (uint32_t x = 0; x < fw; x++) {
            const bool in_logo = x >= x0 && x < x0 + iw && y >= y0 && y < y0 + ih;
            const uint16_t want = in_logo ? expected_pixel(x - x0, y - y0) : kBg;
            INFO("x=" << x << " y=" << y);
            REQUIRE(frame[y * fw + x] == want);
        }
    }
}

TEST_CASE("a logo larger than the frame shows its middle", "[esp32][boot_splash]") {
    const uint32_t fw = 4, fh = 3, iw = 8, ih = 7;
    std::vector<uint16_t> frame(fw * fh, 0xFFFF);
    const std::vector<uint16_t> img = coordinate_image(iw, ih);
    boot_splash_compose(frame.data(), fw, fh, kBg, img.data(), iw, ih);

    for (uint32_t y = 0; y < fh; y++) {
        for (uint32_t x = 0; x < fw; x++) {
            INFO("x=" << x << " y=" << y);
            REQUIRE(frame[y * fw + x] == expected_pixel(x + 2, y + 2));
        }
    }
}

TEST_CASE("a splash that did not decode leaves the plain background", "[esp32][boot_splash]") {
    std::vector<uint16_t> frame(30, 0xFFFF);
    boot_splash_compose(frame.data(), 6, 5, kBg, nullptr, 0, 0);
    for (uint16_t px : frame) {
        REQUIRE(px == kBg);
    }
}
