// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_thumbnail_scaling.cpp
 * @brief Unit tests for ThumbnailProcessor scaling behavior
 *
 * A CONTAIN target gets the whole image fitted inside the target rect,
 * preserving aspect ratio; a COVER target gets exactly the rect, cut from
 * the middle of the source.
 */

#include "../../include/thumbnail_processor.h"
#include "../test_helpers/thumbnail_test_png.h"
#include "../test_helpers/unique_temp_dir.h"
#include "lodepng_encode.h"
#include "lvgl.h"

#include <fstream>

#include "../catch_amalgamated.hpp"

using helix::plan_thumbnail_scale;
using helix::ThumbnailFit;
using helix::ThumbnailProcessor;
using helix::ThumbnailTarget;

namespace {

/// The processor is a singleton and keeps the first cache directory it is
/// given, so the directory is this process's own and goes when the process does.
helix::test::ScopedTempDir& scaling_cache_dir() {
    static helix::test::ScopedTempDir dir("helix_thumb_test_scaling");
    return dir;
}

} // namespace

// ============================================================================
// Test PNG data (solid-color images of various aspect ratios); the square
// 10x10 one is kTinyPng
// ============================================================================

// clang-format off
// Wide 40x20 PNG (2:1 aspect ratio, 93 bytes)
static const std::vector<uint8_t> png_40x20 = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x14,
    0x08, 0x02, 0x00, 0x00, 0x00, 0x70, 0x24, 0xE8, 0xEC, 0x00, 0x00, 0x00,
    0x24, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x68, 0x70, 0x50, 0x18,
    0x10, 0xC4, 0x30, 0x6A, 0xF1, 0xA8, 0xC5, 0xA3, 0x16, 0x8F, 0x5A, 0x3C,
    0x6A, 0xF1, 0xA8, 0xC5, 0xA3, 0x16, 0x8F, 0x5A, 0x3C, 0x72, 0x2C, 0x06,
    0x00, 0x8F, 0x66, 0xBC, 0x1F, 0xAC, 0x5F, 0xFA, 0xAA, 0x00, 0x00, 0x00,
    0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

// Tall 20x40 PNG (1:2 aspect ratio, 93 bytes)
static const std::vector<uint8_t> png_20x40 = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x14, 0x00, 0x00, 0x00, 0x28,
    0x08, 0x02, 0x00, 0x00, 0x00, 0x71, 0x53, 0x4D, 0x8C, 0x00, 0x00, 0x00,
    0x24, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0x68, 0x70, 0x50, 0x20,
    0x1B, 0x31, 0x8C, 0x6A, 0x1E, 0xD5, 0x3C, 0xAA, 0x79, 0x54, 0xF3, 0xA8,
    0xE6, 0x51, 0xCD, 0xA3, 0x9A, 0x47, 0x35, 0x8F, 0x6A, 0x26, 0x17, 0x01,
    0x00, 0xE9, 0x0F, 0xBC, 0x1F, 0x9B, 0x10, 0x7D, 0x45, 0x00, 0x00, 0x00,
    0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

// Very wide 100x30 PNG (10:3 aspect ratio, 136 bytes)
static const std::vector<uint8_t> png_100x30 = {
    0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D,
    0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x1E,
    0x08, 0x02, 0x00, 0x00, 0x00, 0x55, 0x39, 0x2C, 0xA4, 0x00, 0x00, 0x00,
    0x4F, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0xED, 0xD0, 0x41, 0x09, 0x00,
    0x20, 0x00, 0xC0, 0x40, 0xA3, 0x18, 0xC5, 0x68, 0x46, 0xB7, 0x82, 0xBE,
    0x86, 0x70, 0xB0, 0x00, 0xE3, 0xC6, 0x5E, 0x53, 0x97, 0x8D, 0xFC, 0xE0,
    0xA3, 0x60, 0xC1, 0x82, 0x95, 0x07, 0x0B, 0x16, 0xAC, 0x3C, 0x58, 0xB0,
    0x60, 0xE5, 0xC1, 0x82, 0x05, 0x2B, 0x0F, 0x16, 0x2C, 0x58, 0x79, 0xB0,
    0x60, 0xC1, 0xCA, 0x83, 0x05, 0x0B, 0x56, 0x1E, 0x2C, 0x58, 0xB0, 0xF2,
    0x60, 0xC1, 0x82, 0x95, 0x07, 0xEB, 0xA1, 0x03, 0x84, 0xCF, 0x41, 0x97,
    0x89, 0x80, 0xCF, 0xC1, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44,
    0xAE, 0x42, 0x60, 0x82};
// clang-format on

// ============================================================================
// Scaling invariant: output dimensions never exceed target (CONTAIN strategy)
// ============================================================================

TEST_CASE("ThumbnailProcessor output fits within target dimensions",
          "[assets][processor][scaling]") {
    auto& processor = ThumbnailProcessor::instance();

    // Ensure cache dir exists
    std::string cache_dir = processor.get_cache_dir();
    if (cache_dir.empty()) {
        processor.set_cache_dir(scaling_cache_dir().path());
    }

    ThumbnailTarget target;
    target.width = 160;
    target.height = 160;
    target.color_format = 0x10; // ARGB8888

    SECTION("Square source fits exactly") {
        auto result = processor.process_sync(kTinyPng, "test_sq_10x10.png", target);
        REQUIRE(result.success);
        CHECK(result.output_width <= target.width);
        CHECK(result.output_height <= target.height);
        // Square source + square target = exact fit
        CHECK(result.output_width == target.width);
        CHECK(result.output_height == target.height);
    }

    SECTION("Wide source: width constrained, height smaller") {
        // 40x20 (2:1) → target 160x160 → should be 160x80
        auto result = processor.process_sync(png_40x20, "test_wide_40x20.png", target);
        REQUIRE(result.success);
        CHECK(result.output_width <= target.width);
        CHECK(result.output_height <= target.height);
        INFO("Output: " << result.output_width << "x" << result.output_height);
        // Width should be the constraining axis
        CHECK(result.output_width == 160);
        CHECK(result.output_height == 80);
    }

    SECTION("Tall source: height constrained, width smaller") {
        // 20x40 (1:2) → target 160x160 → should be 80x160
        auto result = processor.process_sync(png_20x40, "test_tall_20x40.png", target);
        REQUIRE(result.success);
        CHECK(result.output_width <= target.width);
        CHECK(result.output_height <= target.height);
        INFO("Output: " << result.output_width << "x" << result.output_height);
        // Height should be the constraining axis
        CHECK(result.output_width == 80);
        CHECK(result.output_height == 160);
    }

    SECTION("Very wide source: extreme aspect ratio stays within bounds") {
        // 100x30 (10:3) → target 160x160 → should be 160x48
        auto result = processor.process_sync(png_100x30, "test_vwide_100x30.png", target);
        REQUIRE(result.success);
        CHECK(result.output_width <= target.width);
        CHECK(result.output_height <= target.height);
        INFO("Output: " << result.output_width << "x" << result.output_height);
    }

    SECTION("Small target with non-square source") {
        ThumbnailTarget small_target;
        small_target.width = 120;
        small_target.height = 120;
        small_target.color_format = 0x10;

        // 40x20 → target 120x120 → should be 120x60
        auto result = processor.process_sync(png_40x20, "test_wide_small_target.png", small_target);
        REQUIRE(result.success);
        CHECK(result.output_width <= small_target.width);
        CHECK(result.output_height <= small_target.height);
    }

    SECTION("Large target with non-square source") {
        ThumbnailTarget large_target;
        large_target.width = 220;
        large_target.height = 220;
        large_target.color_format = 0x10;

        // 20x40 → target 220x220 → should be 110x220
        auto result = processor.process_sync(png_20x40, "test_tall_large_target.png", large_target);
        REQUIRE(result.success);
        CHECK(result.output_width <= large_target.width);
        CHECK(result.output_height <= large_target.height);
    }
}

TEST_CASE("ThumbnailProcessor preserves aspect ratio", "[assets][processor][scaling]") {
    auto& processor = ThumbnailProcessor::instance();

    std::string cache_dir = processor.get_cache_dir();
    if (cache_dir.empty()) {
        processor.set_cache_dir(scaling_cache_dir().path());
    }

    ThumbnailTarget target;
    target.width = 160;
    target.height = 160;
    target.color_format = 0x10;

    SECTION("2:1 aspect ratio preserved") {
        auto result = processor.process_sync(png_40x20, "test_ar_2to1.png", target);
        REQUIRE(result.success);
        // 2:1 ratio means width should be ~2x height
        float ratio = static_cast<float>(result.output_width) / result.output_height;
        CHECK(ratio == Catch::Approx(2.0f).margin(0.1f));
    }

    SECTION("1:2 aspect ratio preserved") {
        auto result = processor.process_sync(png_20x40, "test_ar_1to2.png", target);
        REQUIRE(result.success);
        // 1:2 ratio means height should be ~2x width
        float ratio = static_cast<float>(result.output_height) / result.output_width;
        CHECK(ratio == Catch::Approx(2.0f).margin(0.1f));
    }
}

// ============================================================================
// Cover: the box filled exactly by the middle of the source
// ============================================================================

namespace {

ThumbnailTarget cover_box(int w, int h) {
    ThumbnailTarget t;
    t.width = w;
    t.height = h;
    t.fit = ThumbnailFit::Cover;
    return t;
}

struct PlanRow {
    int src_w, src_h, box_w, box_h;
    int crop_x, crop_y, crop_w, crop_h;
};

} // namespace

TEST_CASE("Cover takes the centered window with the box's shape", "[assets][processor][scaling]") {
    // Expected windows worked by hand: the source's short side kept, the long
    // side cut to the box's aspect, rounded to the nearest pixel, centered.
    const PlanRow rows[] = {
        // 16:9 frame into a tall card: the middle 458 of 1280 columns.
        {1280, 720, 143, 225, 411, 0, 458, 720},
        // A wide strip into a 3:1 box: the middle 300 of 1000 columns.
        {1000, 100, 30, 10, 350, 0, 300, 100},
        // Tall source into a square: the middle 20 of 40 rows.
        {20, 40, 160, 160, 0, 10, 20, 20},
        // Same shape: the whole source.
        {320, 180, 160, 90, 0, 0, 320, 180},
        // Wide source into a wide box that is wider still: rows are cut.
        {300, 200, 200, 50, 0, 62, 300, 75},
        // A sliver never shrinks to nothing.
        {1, 1000, 200, 100, 0, 499, 1, 1},
    };
    for (const PlanRow& r : rows) {
        const auto plan = plan_thumbnail_scale(r.src_w, r.src_h, cover_box(r.box_w, r.box_h));
        INFO(r.src_w << "x" << r.src_h << " into " << r.box_w << "x" << r.box_h);
        CHECK(plan.crop_x == r.crop_x);
        CHECK(plan.crop_y == r.crop_y);
        CHECK(plan.crop_w == r.crop_w);
        CHECK(plan.crop_h == r.crop_h);
        CHECK(plan.out_w == r.box_w);
        CHECK(plan.out_h == r.box_h);
    }
}

TEST_CASE("Contain scales the whole source inside the box", "[assets][processor][scaling]") {
    ThumbnailTarget box;
    box.width = 160;
    box.height = 160;
    const auto plan = plan_thumbnail_scale(40, 20, box);
    CHECK(plan.crop_x == 0);
    CHECK(plan.crop_y == 0);
    CHECK(plan.crop_w == 40);
    CHECK(plan.crop_h == 20);
    CHECK(plan.out_w == 160);
    CHECK(plan.out_h == 80);
}

TEST_CASE("A cover thumbnail is the box's size, cut from the source's middle",
          "[assets][processor][scaling]") {
    auto& processor = ThumbnailProcessor::instance();
    if (processor.get_cache_dir().empty()) {
        processor.set_cache_dir(scaling_cache_dir().path());
    }

    // 30x10: red, green and blue bands, 10 columns each. A 10x10 cover keeps
    // only the green middle.
    std::vector<unsigned char> rgba(30 * 10 * 4);
    for (int y = 0; y < 10; ++y) {
        for (int x = 0; x < 30; ++x) {
            unsigned char* px = &rgba[(y * 30 + x) * 4];
            px[0] = x < 10 ? 255 : 0;
            px[1] = (x >= 10 && x < 20) ? 255 : 0;
            px[2] = x >= 20 ? 255 : 0;
            px[3] = 255;
        }
    }
    unsigned char* png = nullptr;
    size_t png_size = 0;
    REQUIRE(lodepng_encode32(&png, &png_size, rgba.data(), 30, 10) == 0);
    const std::vector<uint8_t> bytes(png, png + png_size);
    lv_free(png);

    const auto result = processor.process_sync(bytes, "test_cover_bands.png", cover_box(10, 10));
    REQUIRE(result.success);
    CHECK(result.output_width == 10);
    CHECK(result.output_height == 10);
    CHECK(result.output_path.find("_10x10_cover_") != std::string::npos);

    std::ifstream in(result.output_path.substr(2), std::ios::binary);
    const std::vector<uint8_t> file((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
    REQUIRE(file.size() == sizeof(lv_image_header_t) + 10 * 10 * 4);
    // ARGB8888 is stored B,G,R,A. The edge columns, where a band would leak in.
    const uint8_t* pixels = file.data() + sizeof(lv_image_header_t);
    const uint8_t* left = pixels + (5 * 10 + 0) * 4;
    const uint8_t* right = pixels + (5 * 10 + 9) * 4;
    CHECK((int(left[0]) == 0 && int(left[1]) == 255 && int(left[2]) == 0));
    CHECK((int(right[0]) == 0 && int(right[1]) == 255 && int(right[2]) == 0));
}

TEST_CASE("ThumbnailProcessor handles invalid input", "[assets][processor][scaling]") {
    auto& processor = ThumbnailProcessor::instance();

    std::string cache_dir = processor.get_cache_dir();
    if (cache_dir.empty()) {
        processor.set_cache_dir(scaling_cache_dir().path());
    }

    ThumbnailTarget target;
    target.width = 160;
    target.height = 160;
    target.color_format = 0x10;

    SECTION("Empty PNG data fails gracefully") {
        std::vector<uint8_t> empty;
        auto result = processor.process_sync(empty, "test_empty.png", target);
        CHECK_FALSE(result.success);
        CHECK_FALSE(result.error.empty());
    }

    SECTION("Garbage data fails gracefully") {
        std::vector<uint8_t> garbage = {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01, 0x02, 0x03};
        auto result = processor.process_sync(garbage, "test_garbage.png", target);
        CHECK_FALSE(result.success);
    }
}
