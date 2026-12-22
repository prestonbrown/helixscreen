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
