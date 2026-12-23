// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// write_lvgl_bin(): the header, the pixels, and a staging file per writer renamed into place.

#include "../../include/lvgl_image_writer.h"
#include "../test_helpers/unique_temp_dir.h"
#include "lvgl/lvgl.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

static std::vector<uint8_t> read_file_bytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f)
        return {};
    auto size = f.tellg();
    f.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    f.read(reinterpret_cast<char*>(buf.data()), size);
    return buf;
}

static int staging_files_in(const std::string& dir) {
    int count = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        count += e.path().string().find(".tmp") != std::string::npos;
    }
    return count;
}

TEST_CASE("write_lvgl_bin returns false on write failure (bad path)", "[lvgl_image_writer]") {
    // Path to a non-existent directory - opening the file should fail
    std::string bad_path = "/no_such_directory_abc123/test.bin";

    constexpr int width = 4;
    constexpr int height = 4;
    constexpr uint8_t cf = 0x10;
    std::vector<uint8_t> pixels(width * height * 4, 0x00);

    REQUIRE_FALSE(write_lvgl_bin(bad_path, width, height, cf, pixels.data(), pixels.size()));
}

TEST_CASE("write_lvgl_bin round-trip: write then read back and verify header",
          "[lvgl_image_writer]") {
    helix::test::ScopedTempDir dir("lvgl_writer_roundtrip");
    const std::string out_path = dir.file("roundtrip_test.bin");

    constexpr int width = 100;
    constexpr int height = 75;
    constexpr uint8_t cf = 0x10;
    constexpr size_t pixel_bytes = width * height * 4;

    // Fill with recognizable pattern
    std::vector<uint8_t> pixels(pixel_bytes);
    for (size_t i = 0; i < pixel_bytes; ++i) {
        pixels[i] = static_cast<uint8_t>(i & 0xFF);
    }

    REQUIRE(write_lvgl_bin(out_path, width, height, cf, pixels.data(), pixels.size()));

    // Read back
    auto data = read_file_bytes(out_path);
    REQUIRE(data.size() == sizeof(lv_image_header_t) + pixel_bytes);

    // Verify header fields
    lv_image_header_t header;
    std::memcpy(&header, data.data(), sizeof(header));
    REQUIRE(header.magic == LV_IMAGE_HEADER_MAGIC);
    REQUIRE(header.w == width);
    REQUIRE(header.h == height);
    REQUIRE(static_cast<uint8_t>(header.cf) == cf);
    REQUIRE(header.stride == width * 4);

    // Verify pixel data matches what we wrote
    const uint8_t* read_pixels = data.data() + sizeof(lv_image_header_t);
    REQUIRE(std::memcmp(read_pixels, pixels.data(), pixel_bytes) == 0);
    CHECK(staging_files_in(dir.path()) == 0);
}

TEST_CASE("Concurrent writers to one path do not interleave into a shared temp file",
          "[assets][image_writer][threading][960]") {
    // Two thumbnail workers can resolve to one output path, so each writer stages in its own file:
    // the result is exactly one writer's bytes, never a blend. Writers carry different bytes, and
    // the payload spans many write(2) calls or the race never shows. A regression net, not a proof.
    helix::test::ScopedTempDir dir("lvgl_writer_race");
    const std::string out_path = dir.file("contended.bin");

    constexpr int WIDTH = 512;
    constexpr int HEIGHT = 512;
    constexpr size_t kPixelBytes = WIDTH * HEIGHT * 4;
    constexpr int kWriters = 8;

    std::vector<std::thread> writers;
    writers.reserve(kWriters);
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            // Each writer fills with its own distinct byte.
            std::vector<uint8_t> pixels(kPixelBytes, static_cast<uint8_t>(0x10 + w));
            for (int rep = 0; rep < 30; ++rep) {
                write_lvgl_bin(out_path, WIDTH, HEIGHT,
                               static_cast<uint8_t>(LV_COLOR_FORMAT_ARGB8888), pixels.data(),
                               pixels.size());
            }
        });
    }
    for (auto& t : writers) {
        t.join();
    }

    auto data = read_file_bytes(out_path);
    REQUIRE(data.size() == sizeof(lv_image_header_t) + kPixelBytes);

    // A torn file mixes fills.
    const uint8_t* px = data.data() + sizeof(lv_image_header_t);
    const uint8_t first = px[0];
    bool uniform = true;
    for (size_t i = 0; i < kPixelBytes; ++i) {
        if (px[i] != first) {
            uniform = false;
            break;
        }
    }
    CHECK(uniform);
    CHECK(first >= 0x10);
    CHECK(first < static_cast<uint8_t>(0x10 + kWriters));

    CHECK(staging_files_in(dir.path()) == 0);
}

TEST_CASE("write_lvgl_bin sizes rows by the color format and refuses short data",
          "[lvgl_image_writer]") {
    helix::test::ScopedTempDir dir("lvgl_writer_a8");
    std::vector<uint8_t> mask(10 * 4, 0x7F);
    REQUIRE(
        write_lvgl_bin(dir.file("a8.bin"), 10, 4, LV_COLOR_FORMAT_A8, mask.data(), mask.size()));
    const auto data = read_file_bytes(dir.file("a8.bin"));
    REQUIRE(data.size() == sizeof(lv_image_header_t) + mask.size());
    lv_image_header_t header;
    std::memcpy(&header, data.data(), sizeof(header));
    CHECK(header.stride == 10);

    // Data that does not fill the image would be read past its end.
    CHECK_FALSE(
        write_lvgl_bin(dir.file("short.bin"), 10, 5, LV_COLOR_FORMAT_A8, mask.data(), mask.size()));
    CHECK_FALSE(std::filesystem::exists(dir.file("short.bin")));
}
