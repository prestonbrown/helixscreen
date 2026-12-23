// SPDX-License-Identifier: GPL-3.0-or-later

#include "firmware/helixscreen-esp32/components/helixapp/boot_present_gate.h"
#include "firmware/helixscreen-esp32/components/helixapp/boot_splash_compose.h"
#include "firmware/helixscreen-esp32/components/helixapp/boot_splash_rle.h"
#include "stb_image.h"
#include "thumbnail_png_stream.h"
#include "tinfl_inflate.h"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <vector>

#include "../catch_amalgamated.hpp"

// TEST_MIRROR_OK: exercises the shipped ESP32 headers under firmware/helixscreen-esp32/
//                 unmodified. That is production firmware code; this gate only scans
//                 include/ and src/, so a firmware/ include reads to it as none.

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

    const auto* color = reinterpret_cast<const uint16_t*>(got.pixels);
    size_t mismatches = 0;
    for (int i = 0; i < w * h; i++) {
        mismatches += color[i] != rgb565(ref + static_cast<size_t>(i) * 3);
    }
    CHECK(mismatches == 0);
    CHECK(color[0] == kBg);
    stbi_image_free(ref);
    helix::TinflInflate<true>::free(got.pixels);
}

TEST_CASE("the logo sits centered on the background", "[esp32][boot_splash]") {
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

// The K-Touch's first UI frame waits for WiFi's start to return, and never longer than its cap.

namespace {
constexpr int64_t kReady = 7'700'000; // the first frame finished rendering 7.7 s after app start
constexpr int64_t kCap = BOOT_FIRST_PRESENT_MAX_HOLD_US;
} // namespace

TEST_CASE("the first frame waits for WiFi's start to return, up to the cap",
          "[esp32][boot_present_gate]") {
    struct Row {
        bool wifi_returned;
        int64_t after_ready_us;
        bool shows;
    };
    const Row rows[] = {
        {false, 0, false},        {false, kCap - 1, false}, {false, kCap, true},
        {false, 10 * kCap, true}, {true, 0, true},          {true, 150'000, true},
    };
    for (const Row& row : rows) {
        CAPTURE(row.wifi_returned, row.after_ready_us);
        CHECK(boot_first_present_may_start(row.wifi_returned, kReady, kReady + row.after_ready_us,
                                           kCap) == row.shows);
    }
}

namespace {

// Encodes the frame and draws every row back; returns the frame as drawn.
std::vector<uint16_t> round_trip(const std::vector<uint16_t>& frame, uint32_t w, uint32_t h,
                                 size_t* encoded_bytes = nullptr) {
    const size_t bytes = boot_splash_rle_size(frame.data(), w, h);
    REQUIRE(bytes > 0);
    std::vector<uint64_t> block((bytes + 7) / 8);
    const boot_splash_rle_t* rle = boot_splash_rle_encode(frame.data(), w, h, block.data(), bytes);
    REQUIRE(rle != nullptr);
    std::vector<uint16_t> drawn(frame.size(), 0xDEAD);
    for (uint32_t y = 0; y < h; y++) {
        boot_splash_rle_row(rle, y, drawn.data() + static_cast<size_t>(y) * w);
    }
    if (encoded_bytes)
        *encoded_bytes = bytes;
    return drawn;
}

size_t mismatches(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
    size_t n = 0;
    for (size_t i = 0; i < a.size(); i++)
        n += a[i] != b[i];
    return n;
}

} // namespace

TEST_CASE("the committed splash draws back exactly and fits its internal-RAM budget",
          "[esp32][boot_splash_rle]") {
    std::ifstream f(kSplashPath, std::ios::binary);
    REQUIRE(f.good());
    const std::vector<uint8_t> png((std::istreambuf_iterator<char>(f)),
                                   std::istreambuf_iterator<char>());
    const helix::DecodedThumbnail got =
        helix::decode_png_thumbnail<helix::TinflInflate<true>>(png.data(), png.size(), 800, 480);
    REQUIRE(got.failure == helix::ThumbnailDecodeFailure::None);
    const auto* color = reinterpret_cast<const uint16_t*>(got.pixels);

    // The panel's frame, as boot_splash_draw lays it.
    std::vector<uint16_t> frame(800 * 480);
    boot_splash_compose(frame.data(), 800, 480, color[0], color, static_cast<uint32_t>(got.dims.w),
                        static_cast<uint32_t>(got.dims.h));
    helix::TinflInflate<true>::free(got.pixels);

    size_t bytes = 0;
    const std::vector<uint16_t> drawn = round_trip(frame, 800, 480, &bytes);
    CHECK(mismatches(frame, drawn) == 0);
    CHECK(bytes <= BOOT_SPLASH_RLE_MAX_BYTES);
}
