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
    struct Row {
        const char* name;
        int src_w, src_h, box, out_w, out_h;
    };
    const Row rows[] = {
        {"square", 10, 10, 160, 160, 160},
        {"wide", 40, 20, 160, 160, 80},
        {"tall", 20, 40, 220, 110, 220},
        {"very wide", 100, 30, 160, 160, 48},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        ThumbnailTarget box;
        box.width = r.box;
        box.height = r.box;
        const auto plan = plan_thumbnail_scale(r.src_w, r.src_h, box);
        CHECK(plan.crop_x == 0);
        CHECK(plan.crop_y == 0);
        CHECK(plan.crop_w == r.src_w);
        CHECK(plan.crop_h == r.src_h);
        CHECK(plan.out_w == r.out_w);
        CHECK(plan.out_h == r.out_h);
    }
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
