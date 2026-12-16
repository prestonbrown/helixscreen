// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 header unmodified --
//                 firmware/helixscreen-esp32/main/boot_splash_compose.h. That
//                 is production firmware code; this gate only scans include/ and src/, so
//                 a firmware/ include reads to it as no include at all.

/**
 * @file test_esp32_boot_splash.cpp
 * @brief The K-Touch boot splash fills the frame with the background and centres the
 *        logo, converted to the panel's RGB565.
 */

#include "firmware/helixscreen-esp32/main/boot_splash_compose.h"

#include <cstdint>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

constexpr uint16_t kBg = 0x10A2;

// An image whose every pixel is (x, y, 0xAA): its position reads back out of the frame.
std::vector<uint8_t> coordinate_image(uint32_t w, uint32_t h) {
    std::vector<uint8_t> rgb(w * h * 3);
    for (uint32_t y = 0; y < h; y++) {
        for (uint32_t x = 0; x < w; x++) {
            uint8_t* p = &rgb[(y * w + x) * 3];
            p[0] = static_cast<uint8_t>(x << 3);
            p[1] = static_cast<uint8_t>(y << 2);
            p[2] = 0xAA;
        }
    }
    return rgb;
}

uint16_t expected_pixel(uint32_t x, uint32_t y) {
    return static_cast<uint16_t>(((x & 0x1F) << 11) | ((y & 0x3F) << 5) | (0xAA >> 3));
}

} // namespace

TEST_CASE("RGB565 keeps the top bits of each channel in red-green-blue order",
          "[esp32][boot_splash]") {
    const uint8_t white[3] = {0xFF, 0xFF, 0xFF};
    const uint8_t red[3] = {0xF8, 0x00, 0x00};
    const uint8_t green[3] = {0x00, 0xFC, 0x00};
    const uint8_t screen_bg[3] = {0x14, 0x14, 0x17};
    CHECK(boot_splash_rgb565(white) == 0xFFFF);
    CHECK(boot_splash_rgb565(red) == 0xF800);
    CHECK(boot_splash_rgb565(green) == 0x07E0);
    CHECK(boot_splash_rgb565(screen_bg) == kBg);
}

TEST_CASE("the logo sits centred on the background", "[esp32][boot_splash]") {
    const uint32_t fw = 20, fh = 12, iw = 6, ih = 4;
    std::vector<uint16_t> frame(fw * fh, 0xFFFF);
    const std::vector<uint8_t> img = coordinate_image(iw, ih);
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
    const std::vector<uint8_t> img = coordinate_image(iw, ih);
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
