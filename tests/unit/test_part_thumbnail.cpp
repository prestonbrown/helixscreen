// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/first_layer_coach.h"
#include "../../include/gcode_parser.h"
#include "../../include/pa_tuning.h"
#include "../../include/part_thumbnail.h"
#include "../helix_test_fixture.h"
#include "active_material_provider.h"
#include "ams_types.h"
#include "core/base64_field.h"
#include "stb_image.h"

#include <chrono>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::gcode::GCodeThumbnail;
using helix::gcode::get_best_thumbnail_from_content;

namespace {

struct Block {
    int width = 0;
    int height = 0;
    size_t stated_len = 0;
    std::string base64;
};

/// Every "; thumbnail begin" block, read the way a slicer-compatible reader
/// does: header line, "; "-prefixed base64 lines, end line.
std::vector<Block> read_blocks(const std::string& gcode) {
    std::vector<Block> blocks;
    size_t at = 0;
    Block* open = nullptr;
    while (at < gcode.size()) {
        size_t eol = gcode.find('\n', at);
        if (eol == std::string::npos) {
            eol = gcode.size();
        }
        const std::string line = gcode.substr(at, eol - at);
        at = eol + 1;
        int w = 0, h = 0;
        size_t len = 0;
        if (std::sscanf(line.c_str(), "; thumbnail begin %dx%d %zu", &w, &h, &len) == 3) {
            blocks.push_back({w, h, len, {}});
            open = &blocks.back();
        } else if (line == "; thumbnail end") {
            open = nullptr;
        } else if (open && line.rfind("; ", 0) == 0) {
            open->base64 += line.substr(2);
        }
    }
    return blocks;
}

struct Decoded {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
    const uint8_t* at(int x, int y) const {
        return &rgba[(static_cast<size_t>(y) * width + x) * 4];
    }
};

Decoded decode_png(const std::string& png) {
    Decoded d;
    int channels = 0;
    std::unique_ptr<unsigned char, void (*)(void*)> px(
        stbi_load_from_memory(reinterpret_cast<const unsigned char*>(png.data()),
                              static_cast<int>(png.size()), &d.width, &d.height, &channels, 4),
        stbi_image_free);
    if (px) {
        d.rgba.assign(px.get(), px.get() + static_cast<size_t>(d.width) * d.height * 4);
    }
    return d;
}

int opaque_in_middle(const Decoded& img) {
    int n = 0;
    for (int y = img.height / 3; y < 2 * img.height / 3; ++y) {
        for (int x = img.width / 3; x < 2 * img.width / 3; ++x) {
            n += img.at(x, y)[3] > 0 ? 1 : 0;
        }
    }
    return n;
}

/// Thumbnails a slicer-compatible reader accepts: one block per Orca size,
/// stated length matching, each a PNG of the stated size with the part drawn
/// in the middle and the corners left transparent.
void check_thumbnails(const std::string& gcode) {
    const auto blocks = read_blocks(gcode);
    REQUIRE(blocks.size() == std::size(thumbs::kThumbnailSizes));
    for (size_t i = 0; i < blocks.size(); ++i) {
        const Block& b = blocks[i];
        CAPTURE(b.width);
        CHECK(b.width == thumbs::kThumbnailSizes[i]);
        CHECK(b.height == b.width);
        CHECK(b.stated_len == b.base64.size());
        const Decoded img = decode_png(decode_b64_field(b.base64));
        REQUIRE(img.width == b.width);
        REQUIRE(img.height == b.height);
        CHECK(opaque_in_middle(img) > 0);
        const int last = img.width - 1;
        CHECK(img.at(0, 0)[3] == 0);
        CHECK(img.at(last, 0)[3] == 0);
        CHECK(img.at(0, last)[3] == 0);
        CHECK(img.at(last, last)[3] == 0);
    }
}

int luminance(const uint8_t* px) {
    return px[0] * 3 + px[1] * 6 + px[2];
}

} // namespace

TEST_CASE("the PA tower file carries Orca-size thumbnails the app's reader picks",
          "[part_thumbnail]") {
    pa::TestPrintParams p;
    const std::string gcode =
        thumbs::with_thumbnails(pa::generate_test_gcode(p), pa::tower_shape(p), 0xD03030);
    check_thumbnails(gcode);

    const GCodeThumbnail best = get_best_thumbnail_from_content(gcode);
    CHECK(best.width == 300);
    CHECK(best.height == 300);
    const Decoded img = decode_png(std::string(best.png_data.begin(), best.png_data.end()));
    CHECK(img.width == 300);
}

TEST_CASE("the First-Layer Coach file carries thumbnails of its strips", "[part_thumbnail]") {
    coach::PrintParams p;
    const auto layout = coach::fit_strips(p);
    REQUIRE(layout);
    const std::string gcode = thumbs::with_thumbnails(coach::generate_gcode(p, *layout),
                                                      coach::strips_shape(p, *layout), 0x3060D0);
    check_thumbnails(gcode);
    CHECK(get_best_thumbnail_from_content(gcode).width == 300);
}

TEST_CASE("a part thumbnail lights the top and shades the two sides apart", "[part_thumbnail]") {
    // A cube seen from the front-right and above: the top face fills the upper
    // middle, the front face the lower left, the right face the lower right.
    const uint32_t red = 0xC02020;
    const thumbs::Image img = thumbs::render({{0, 0, 0, 10, 10, 10}}, red, 100);
    REQUIRE(img.width == 100);
    auto px = [&img](int x, int y) { return &img.rgba[(static_cast<size_t>(y) * 100 + x) * 4]; };
    const uint8_t* top = px(50, 25);
    const uint8_t* front = px(30, 65);
    const uint8_t* right = px(70, 65);
    REQUIRE(top[3] == 255);
    REQUIRE(front[3] == 255);
    REQUIRE(right[3] == 255);
    CHECK(luminance(top) > luminance(front));
    CHECK(luminance(front) > luminance(right));
    // Every face keeps the filament's hue.
    for (const uint8_t* face : {top, front, right}) {
        CHECK(face[0] > face[1]);
        CHECK(face[0] > face[2]);
    }
}

TEST_CASE("a part thumbnail's edges are anti-aliased", "[part_thumbnail]") {
    const thumbs::Image img = thumbs::render({{0, 0, 0, 10, 10, 10}}, 0xC02020, 100);
    int partial = 0;
    for (size_t i = 3; i < img.rgba.size(); i += 4) {
        partial += (img.rgba[i] > 0 && img.rgba[i] < 255) ? 1 : 0;
    }
    CHECK(partial > 20);
}

TEST_CASE("a nearer box hides the one behind it", "[part_thumbnail]") {
    // A shorter block straight in front of a tall one along the line of sight:
    // the front block's lit top sits over the back block's sides on screen, so lit-top
    // pixels appear in the lower half of the image only when the nearer face wins.
    const thumbs::Image img =
        thumbs::render({{-12, 12, 0, -2, 22, 60}, {0, 0, 0, 10, 10, 30}}, 0xC02020, 120);
    REQUIRE(img.width == 120);
    const thumbs::Image ref = thumbs::render({{0, 0, 0, 10, 10, 10}}, 0xC02020, 120);
    const uint8_t* lit = &ref.rgba[(static_cast<size_t>(30) * 120 + 60) * 4];
    REQUIRE(lit[3] == 255);
    int lit_low = 0;
    for (int y = 60; y < 120; ++y) {
        for (int x = 0; x < 120; ++x) {
            const uint8_t* px = &img.rgba[(static_cast<size_t>(y) * 120 + x) * 4];
            lit_low +=
                (px[3] == 255 && px[0] == lit[0] && px[1] == lit[1] && px[2] == lit[2]) ? 1 : 0;
        }
    }
    CHECK(lit_low > 50);
}

TEST_CASE("thumbnails go after the leading comments and leave the rest of the file alone",
          "[part_thumbnail]") {
    const std::string gcode = "; generated by test\n; layer_height = 0.2\nG28\nG1 X1 E1\n";
    const std::string out = thumbs::with_thumbnails(gcode, {{0, 0, 0, 5, 5, 5}}, std::nullopt);
    const size_t first_block = out.find("; thumbnail begin");
    REQUIRE(first_block != std::string::npos);
    CHECK(out.find("; layer_height = 0.2\n") < first_block);
    CHECK(out.find("G28") > out.rfind("; thumbnail end"));
    CHECK(out.rfind("G28\nG1 X1 E1\n") == out.size() - std::string("G28\nG1 X1 E1\n").size());
    CHECK(out.rfind("; generated by test\n; layer_height = 0.2\n", 0) == 0);

    CHECK(thumbs::with_thumbnails(gcode, {}, std::nullopt) == gcode);
}

TEST_CASE("a spool's color draws the part only when the spool declares one", "[part_thumbnail]") {
    ActiveMaterial red;
    red.color_rgb = 0xC02020;
    ActiveMaterial no_color;
    no_color.color_rgb = kAmsDefaultSlotColor;
    CHECK(declared_color(red) == std::optional<uint32_t>(0xC02020));
    CHECK(declared_color(no_color) == std::nullopt);
    CHECK(declared_color(std::nullopt) == std::nullopt);

    // A lane holding a material but no color draws the default part color,
    // not the slot's gray "no color" value.
    const std::string gcode = "; x\nG28\n";
    CHECK(thumbs::with_thumbnails(gcode, {{0, 0, 0, 5, 5, 5}}, declared_color(no_color)) ==
          thumbs::with_thumbnails(gcode, {{0, 0, 0, 5, 5, 5}}, thumbs::kDefaultPartColor));
}

TEST_CASE_METHOD(HelixTestFixture,
                 "the async thumbnail delivers the same file from a worker thread",
                 "[part_thumbnail]") {
    const std::string gcode = "; x\nG28\n";
    const std::vector<thumbs::Box> shape{{0, 0, 0, 5, 5, 5}};
    std::promise<std::pair<std::string, std::thread::id>> got;
    auto result = got.get_future();
    thumbs::with_thumbnails_async(gcode, shape, 0xC02020, [&got](std::string file) {
        got.set_value({std::move(file), std::this_thread::get_id()});
    });
    REQUIRE(result.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
    const auto [file, thread] = result.get();
    CHECK(file == thumbs::with_thumbnails(gcode, shape, 0xC02020));
    CHECK(thread != std::this_thread::get_id());
}
