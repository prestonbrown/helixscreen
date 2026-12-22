// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_screenshot_png.cpp
 * @brief The ARGB8888 to PNG and BMP writers behind `ctl screenshot`.
 *
 * LVGL's ARGB8888 is B,G,R,A in memory and PNG wants R,G,B,A. The PNG header is parsed by hand:
 * lodepng_decode32() does not return correct pixels in-process with LVGL's lodepng settings.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/unique_temp_dir.h"
#include "screenshot.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// One ARGB8888 pixel in LVGL's memory order (B, G, R, A).
void put_bgra(std::vector<uint8_t>& buf, size_t index, uint8_t b, uint8_t g, uint8_t r, uint8_t a) {
    size_t o = index * 4;
    buf[o + 0] = b;
    buf[o + 1] = g;
    buf[o + 2] = r;
    buf[o + 3] = a;
}

std::vector<uint8_t> read_file(const std::string& path) {
    std::vector<uint8_t> data;
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        return data;
    }
    uint8_t chunk[4096];
    size_t n;
    while ((n = fread(chunk, 1, sizeof(chunk), f)) > 0) {
        data.insert(data.end(), chunk, chunk + n);
    }
    fclose(f);
    return data;
}

uint32_t be32(const std::vector<uint8_t>& d, size_t off) {
    return (static_cast<uint32_t>(d[off]) << 24) | (static_cast<uint32_t>(d[off + 1]) << 16) |
           (static_cast<uint32_t>(d[off + 2]) << 8) | static_cast<uint32_t>(d[off + 3]);
}

} // namespace

TEST_CASE("argb8888_to_rgba swaps red and blue, leaving green and alpha alone",
          "[screenshot][png]") {
    std::vector<uint8_t> argb(4);
    put_bgra(argb, 0, /*b=*/10, /*g=*/20, /*r=*/30, /*a=*/128);
    CHECK(helix::argb8888_to_rgba(argb.data(), 1) == std::vector<uint8_t>{30, 20, 10, 128});
}

TEST_CASE_METHOD(LVGLTestFixture, "write_png emits a PNG of the given size that keeps alpha",
                 "[screenshot][png]") {
    constexpr int W = 3;
    constexpr int H = 2;
    std::vector<uint8_t> argb(static_cast<size_t>(W) * H * 4, 0);
    for (size_t i = 0; i < static_cast<size_t>(W) * H; i++) {
        put_bgra(argb, i, static_cast<uint8_t>(i * 10), 20, 30, i == 1 ? 64 : 255);
    }

    helix::test::ScopedTempDir dir("helix-test-write-png");
    const std::string path = dir.file("out.png");
    REQUIRE(helix::write_png(path.c_str(), argb.data(), W, H));

    const std::vector<uint8_t> png = read_file(path);
    REQUIRE(png.size() > 33); // signature + IHDR at minimum
    CHECK(std::string(png.begin(), png.begin() + 8) == "\x89PNG\r\n\x1a\n");
    CHECK(std::string(png.begin() + 12, png.begin() + 16) == "IHDR");
    CHECK(be32(png, 16) == static_cast<uint32_t>(W));
    CHECK(be32(png, 20) == static_cast<uint32_t>(H));
    CHECK(png[24] == 8); // bits per channel
    CHECK(png[25] == 6); // colour type RGBA
}

TEST_CASE_METHOD(LVGLTestFixture, "write_png rejects a degenerate size", "[screenshot][png]") {
    std::vector<uint8_t> argb(4, 0);
    const std::string absent = helix::test::unique_temp_file("helix-test-absent", "png");
    CHECK_FALSE(helix::write_png(absent.c_str(), argb.data(), 0, 1));
    CHECK_FALSE(helix::write_png(absent.c_str(), argb.data(), 1, 0));
}

TEST_CASE_METHOD(LVGLTestFixture, "write_png reports failure on an unwritable path",
                 "[screenshot][png]") {
    std::vector<uint8_t> argb(4, 0);
    // A directory that cannot exist -> fopen fails, and write_png must say so
    // rather than reporting a successful capture that wrote nothing.
    CHECK_FALSE(helix::write_png("/nonexistent-dir-helix/shot.png", argb.data(), 1, 1));
}

TEST_CASE_METHOD(LVGLTestFixture, "write_bmp reports a failed write", "[screenshot][bmp]") {
    // /dev/full opens for writing and fails every write with ENOSPC. A host
    // without it cannot stage the failure.
    FILE* probe = fopen("/dev/full", "wb");
    if (!probe) {
        SKIP("no /dev/full on this host");
    }
    fclose(probe);

    // 64 rows of 256 bytes: more than one stdio buffer, so fwrite() itself comes up short.
    std::vector<uint8_t> argb(64 * 64 * 4, 0xff);
    CHECK_FALSE(helix::write_bmp("/dev/full", argb.data(), 64, 64));
}

TEST_CASE_METHOD(LVGLTestFixture, "write_bmp writes the header and every row",
                 "[screenshot][bmp]") {
    helix::test::ScopedTempDir dir("helix-test-write-bmp");
    const std::string path = dir.file("out.bmp");
    std::vector<uint8_t> argb(3 * 2 * 4, 0x5a);

    REQUIRE(helix::write_bmp(path.c_str(), argb.data(), 3, 2));

    // 54 bytes of header, then 32 bits per pixel.
    std::vector<uint8_t> written = read_file(path);
    CHECK(written.size() == 54 + 3 * 2 * 4);
    CHECK((written.size() >= 2 && written[0] == 'B' && written[1] == 'M'));
}
