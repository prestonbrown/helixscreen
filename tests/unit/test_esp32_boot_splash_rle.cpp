// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: exercises the shipped ESP32 headers unmodified --
//                 firmware/helixscreen-esp32/components/helixapp/boot_splash_rle.h and
//                 boot_splash_compose.h. That is production firmware code; this gate only
//                 scans include/ and src/, so a firmware/ include reads to it as no include.

/**
 * @file test_esp32_boot_splash_rle.cpp
 * @brief The K-Touch boot splash, run-length encoded for internal RAM, draws back every
 *        row exactly, and the committed splash fits the internal-RAM budget.
 */

#include "firmware/helixscreen-esp32/components/helixapp/boot_splash_compose.h"
#include "firmware/helixscreen-esp32/components/helixapp/boot_splash_rle.h"
#include "thumbnail_png_stream.h"
#include "tinfl_inflate.h"

#include <cstdint>
#include <fstream>
#include <iterator>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

constexpr const char* kSplashPath =
    "firmware/helixscreen-esp32/components/helixapp/boot_splash.png";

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
    const auto* colour = reinterpret_cast<const uint16_t*>(got.pixels);

    // The panel's frame, as boot_splash_draw lays it.
    std::vector<uint16_t> frame(800 * 480);
    boot_splash_compose(frame.data(), 800, 480, colour[0], colour,
                        static_cast<uint32_t>(got.dims.w), static_cast<uint32_t>(got.dims.h));
    helix::TinflInflate<true>::free(got.pixels);

    size_t bytes = 0;
    const std::vector<uint16_t> drawn = round_trip(frame, 800, 480, &bytes);
    CHECK(mismatches(frame, drawn) == 0);
    CHECK(bytes <= BOOT_SPLASH_RLE_MAX_BYTES);
}

TEST_CASE("runs of every length draw back, short and long, across rows",
          "[esp32][boot_splash_rle]") {
    // Each row holds runs of 1, 2, ... pixels in turn, so every short length, the
    // switch to the long form at 9, and long runs all appear.
    const uint32_t w = 300, h = 6;
    std::vector<uint16_t> frame(w * h);
    for (uint32_t y = 0; y < h; y++) {
        uint32_t x = 0, len = 1, c = y;
        while (x < w) {
            for (uint32_t i = 0; i < len && x < w; i++, x++)
                frame[y * w + x] = static_cast<uint16_t>(0x1000 + (c % 5));
            c++;
            len++;
        }
    }
    CHECK(mismatches(frame, round_trip(frame, w, h)) == 0);
}

TEST_CASE("a run longer than the long form holds splits and draws back",
          "[esp32][boot_splash_rle]") {
    const uint32_t w = BOOT_SPLASH_RLE_LONG_MAX + 300, h = 2;
    std::vector<uint16_t> frame(w * h, 0x10A2);
    frame[w + 5] = 0xFFFF;
    CHECK(mismatches(frame, round_trip(frame, w, h)) == 0);
}

TEST_CASE("the 32nd colour, which has no short form, draws back in short runs",
          "[esp32][boot_splash_rle]") {
    const uint32_t w = 64, h = 1;
    std::vector<uint16_t> frame(w * h);
    // Colours 0-31 one pixel each, then the last colour again in runs of 1 and 3.
    for (uint32_t i = 0; i < 32; i++)
        frame[i] = static_cast<uint16_t>(0x0100 + i);
    for (uint32_t i = 32; i < w; i++)
        frame[i] = (i % 4 == 0) ? 0x0100 : 0x011F;
    CHECK(mismatches(frame, round_trip(frame, w, h)) == 0);
}

TEST_CASE("a frame with more colours than the palette is refused", "[esp32][boot_splash_rle]") {
    const uint32_t w = 33, h = 1;
    std::vector<uint16_t> frame(w);
    for (uint32_t i = 0; i < w; i++)
        frame[i] = static_cast<uint16_t>(i);
    CHECK(boot_splash_rle_size(frame.data(), w, h) == 0);
    std::vector<uint64_t> block(1024);
    CHECK(boot_splash_rle_encode(frame.data(), w, h, block.data(), block.size() * 8) == nullptr);
}

TEST_CASE("a block smaller than the encoding is refused", "[esp32][boot_splash_rle]") {
    const uint32_t w = 16, h = 2;
    std::vector<uint16_t> frame(w * h, 0x10A2);
    const size_t bytes = boot_splash_rle_size(frame.data(), w, h);
    REQUIRE(bytes > 0);
    std::vector<uint64_t> block(bytes);
    CHECK(boot_splash_rle_encode(frame.data(), w, h, block.data(), bytes - 1) == nullptr);
    CHECK(boot_splash_rle_encode(frame.data(), w, h, block.data(), bytes) != nullptr);
}
