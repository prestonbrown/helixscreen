// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/thumbnail_processor.h"
#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/thumbnail_processor_test_access.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/update_queue.h"
#include "http_request_epoch.h"
#include "lodepng_encode.h"
#include "lvgl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "thumbnail_cache.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::plan_thumbnail_scale;
using helix::ThumbnailFit;
using helix::ThumbnailProcessor;
using helix::ThumbnailSize;
using helix::ThumbnailTarget;

namespace {

/// The processor is a singleton and keeps the first cache directory it is
/// given, so the directory is this process's own and goes when the process does.
helix::test::ScopedTempDir& scaling_cache_dir() {
    static helix::test::ScopedTempDir dir("helix_thumb_test_scaling");
    return dir;
}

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

// print_file_card.xml centers the art, then style_translate_y="#preview_offset_y"
// (-12% of the image's own height) lifts it clear of the metadata overlay. Returns
// the gap between the card's top edge and the art's top edge; negative means the
// top of the model is cropped.
double art_top_gap(int card_height, int side) {
    return (card_height - side) / 2.0 - 0.12 * side;
}

void put_be32(std::vector<uint8_t>& v, uint32_t x) {
    for (int s = 24; s >= 0; s -= 8)
        v.push_back(static_cast<uint8_t>(x >> s));
}

void put_chunk(std::vector<uint8_t>& v, const char* type, const std::vector<uint8_t>& body) {
    put_be32(v, static_cast<uint32_t>(body.size()));
    v.insert(v.end(), type, type + 4);
    v.insert(v.end(), body.begin(), body.end());
    put_be32(v, 0); // stb_image does not verify CRCs
}

/// A structurally complete PNG whose IHDR claims w x h but whose pixel data is
/// junk. A decoder that reaches the IDAT fails with a decode error; only a
/// header check can produce the size error.
std::vector<uint8_t> png_claiming(uint32_t w, uint32_t h) {
    std::vector<uint8_t> v = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<uint8_t> ihdr;
    put_be32(ihdr, w);
    put_be32(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 6, 0, 0, 0});
    put_chunk(v, "IHDR", ihdr);
    put_chunk(v, "IDAT", std::vector<uint8_t>(32, 0x55));
    put_chunk(v, "IEND", {});
    return v;
}

} // namespace

// Unit tests for ThumbnailProcessor scaling behavior
//
// A CONTAIN target gets the whole image fitted inside the target rect,
// preserving aspect ratio; a COVER target gets exactly the rect, cut from
// the middle of the source.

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

// Which thumbnail an unmeasured box takes, and the size a thumbnail is scaled to

TEST_CASE("ThumbnailProcessor picks the target from the longer side", "[assets][processor]") {
    struct Row {
        int width;
        int height;
        ThumbnailSize size;
        int side;
    };
    const Row rows[] = {
        {480, 320, ThumbnailSize::Card, 120},   {481, 320, ThumbnailSize::Card, 160},
        {800, 800, ThumbnailSize::Card, 160},   {801, 600, ThumbnailSize::Card, 220},
        {600, 1024, ThumbnailSize::Card, 220},  {3840, 2160, ThumbnailSize::Card, 220},
        {0, 0, ThumbnailSize::Card, 120},       {-100, 480, ThumbnailSize::Card, 120},
        {800, -1, ThumbnailSize::Card, 120},    {480, 320, ThumbnailSize::Detail, 200},
        {800, 480, ThumbnailSize::Detail, 300}, {1024, 600, ThumbnailSize::Detail, 400},
        {0, 0, ThumbnailSize::Detail, 200},
    };
    for (const auto& row : rows) {
        INFO(row.width << "x" << row.height << " size " << static_cast<int>(row.size));
        auto target =
            ThumbnailProcessor::get_target_for_resolution(row.width, row.height, row.size);
        CHECK(target.width == row.side);
        CHECK(target.height == row.side);
        CHECK(target.color_format == 0x10);
    }
}

TEST_CASE("A Card target fits the measured card", "[assets][processor][1208]") {
    // Restore the ladder for every other test in the binary.
    struct HintReset {
        ~HintReset() {
            ThumbnailProcessor::set_card_size_hint(0, 0);
        }
    } reset;

    helix::test::SampleChecks samples;
    int cards = 0;
    for (int w = 130; w <= 230; w += 2) {
        for (int h = 90; h <= 260; h += 2) {
            auto target = ThumbnailProcessor::get_target_for_card(w, h);
            INFO("card " << w << "x" << h << " -> " << target.width << "x" << target.height);
            SAMPLE_REQUIRE(samples, target.width <= w, w * 1000 + h);
            SAMPLE_REQUIRE(samples, art_top_gap(h, target.height) >= 0.0, w * 1000 + h);
            // Sides snap to a multiple of 4 so the .bin cache stays small.
            SAMPLE_REQUIRE(samples, target.width % 4 == 0, w * 1000 + h);
            cards++;
        }
    }
    REQUIRE(cards == 51 * 86);
    samples.done(3 * static_cast<std::size_t>(cards));

    struct Row {
        const char* name;
        int width;
        int height;
        int side;
    };
    const Row rows[] = {
        {"ceiling", 400, 600, 220},
        {"floor", 20, 20, 64},
        {"zero", 0, 0, 120},
        {"negative", -138, -115, 120},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        auto target = ThumbnailProcessor::get_target_for_card(row.width, row.height);
        CHECK(target.width == row.side);
        CHECK(target.height == row.side);
        CHECK(target.color_format == 0x10);
    }

    // The hint applies to Card lookups only, and clearing it restores the ladder.
    ThumbnailProcessor::set_card_size_hint(0, 0);
    const auto ladder = ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card);
    const auto detail = ThumbnailProcessor::get_target_for_display(ThumbnailSize::Detail);

    ThumbnailProcessor::set_card_size_hint(-5, 115);
    CHECK(ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card) == ladder);

    ThumbnailProcessor::set_card_size_hint(138, 115);
    const auto hinted = ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card);
    CHECK(hinted == ThumbnailProcessor::get_target_for_card(138, 115));
    CHECK_FALSE(hinted == ladder);
    CHECK(ThumbnailProcessor::get_target_for_display(ThumbnailSize::Detail) == detail);

    ThumbnailProcessor::set_card_size_hint(0, 0);
    CHECK(ThumbnailProcessor::get_target_for_display(ThumbnailSize::Card) == ladder);
}

TEST_CASE_METHOD(HelixTestFixture, "ThumbnailProcessor rejects oversize dimensions from the header",
                 "[thumbnail][limits]") {
    auto* proc = ThumbnailProcessorTestAccess::make();
    helix::ThumbnailTarget target;

    auto big = proc->process_sync(png_claiming(8000, 8000), "big.png", target);
    CHECK_FALSE(big.success);
    CHECK(big.error.find("too large") != std::string::npos);

    auto wide = proc->process_sync(png_claiming(4097, 16), "wide.png", target);
    CHECK(wide.error.find("too large") != std::string::npos);

    // Within the cap the decoder is reached, and the junk IDAT fails there.
    auto ok_size = proc->process_sync(png_claiming(64, 64), "ok.png", target);
    CHECK(ok_size.error.find("too large") == std::string::npos);

    ThumbnailProcessorTestAccess::destroy(proc);
}

// A pre-scaled thumbnail is named for the printer it was requested on, even when a
// switch lands while it waits for a worker.

TEST_CASE_METHOD(HelixTestFixture,
                 "Thumbnail processor names its output with the key taken at submit",
                 "[thumbnail][multi-printer]") {
    std::ifstream file("assets/images/benchy_thumbnail_white.png", std::ios::binary);
    REQUIRE(file);
    const std::vector<uint8_t> png((std::istreambuf_iterator<char>(file)),
                                   std::istreambuf_iterator<char>());

    const auto dir = std::filesystem::temp_directory_path() / "helix_thumb_printer_key";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    helix::ThumbnailProcessor* proc = ThumbnailProcessorTestAccess::make();
    proc->set_cache_dir(dir.string());

    helix::http_epoch::set_base_url("http://10.0.0.1:7125", true);
    const std::string key_at_submit = helix::thumbnail_hash("benchy.png");

    // Occupy both workers so the job waits in the queue while the printer changes.
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    proc->submit_test_task([released] { released.wait(); });
    proc->submit_test_task([released] { released.wait(); });

    std::string output_path;
    helix::ThumbnailTarget target;
    target.width = 120;
    target.height = 120;
    proc->process_async(
        png, "benchy.png", target, [&](const std::string& path) { output_path = path; }, nullptr);

    helix::http_epoch::set_base_url("http://10.0.0.2:7125", true);
    REQUIRE(helix::thumbnail_hash("benchy.png") != key_at_submit);
    release.set_value();
    proc->wait_for_completion();
    helix::ui::UpdateQueue::instance().drain_until_empty();

    REQUIRE_FALSE(output_path.empty());
    CHECK(std::filesystem::path(output_path).filename().string().rfind(key_at_submit + "_", 0) ==
          0);

    ThumbnailProcessorTestAccess::destroy(proc);
    std::filesystem::remove_all(dir);
}
