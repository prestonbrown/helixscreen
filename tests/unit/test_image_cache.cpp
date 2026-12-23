// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_gradient_canvas.h"
#include "ui_work_counter.h"

#include "../../include/lvgl_image_writer.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/memory_monitor_test_access.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "image_cache_env.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/core/lv_global.h"           // img_cache: no public reader of its size
#include "lvgl/src/draw/lv_draw_buf_private.h" // handler fields: no public setters
#include "lvgl/src/image/lv_image_decoder_private.h"
#include "lvgl/src/misc/cache/instance/lv_image_cache.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::MemoryInfo;
using helix::MemoryMonitor;
using helix::MemoryPressureLevel;
using helix::MemoryStats;

namespace {

MemoryInfo board_with_total_kb(size_t total_kb) {
    MemoryInfo m;
    m.total_kb = total_kb;
    m.available_kb = total_kb / 2;
    return m;
}

const MemoryInfo kGoodTier = board_with_total_kb(1024 * 1024);

constexpr const char* kImage = "A:assets/images/benchy_thumbnail_white.png";

uint32_t decodes_of(const char* name) {
    for (const auto& [source, n] : helix::ui::image_decode_totals(100000).top) {
        if (source == name) {
            return n;
        }
    }
    return 0;
}

/// Draws an image of kImage on the test screen; each redraw() repaints it.
struct DrawnImage {
    lv_obj_t* img;
    DrawnImage() {
        helix::ui::hook_image_decoders();
        img = lv_image_create(lv_screen_active());
        lv_image_set_src(img, kImage);
        lv_obj_center(img);
    }
    ~DrawnImage() {
        lv_obj_delete(img);
    }
    /// Decodes kImage took across `times` full repaints. Uncached, a repaint decodes
    /// once per band of the test display's draw buffer the image crosses.
    uint32_t redraw(int times) {
        const uint32_t before = decodes_of("benchy_thumbnail_white.png");
        for (int i = 0; i < times; ++i) {
            lv_obj_invalidate(img);
            lv_refr_now(nullptr);
        }
        return decodes_of("benchy_thumbnail_white.png") - before;
    }
};

/// Every test leaves LVGL's cache as the suite expects it: empty and off.
struct CacheOffAfter {
    ~CacheOffAfter() {
        helix::apply_image_cache_bytes(0);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Image cache: a good-tier board decodes a redrawn image once",
                 "[image_cache]") {
    CacheOffAfter off;
    helix::ImageCacheGovernor cache(helix::image_cache_budget_bytes(std::nullopt, kGoodTier));
    cache.on_pressure(MemoryPressureLevel::none);
    DrawnImage image;

    CHECK(image.redraw(3) == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Image cache: a memory warning frees the cached images and caching resumes after",
                 "[image_cache]") {
    CacheOffAfter off;
    helix::ImageCacheGovernor cache(helix::image_cache_budget_bytes(std::nullopt, kGoodTier));
    cache.on_pressure(MemoryPressureLevel::none);
    DrawnImage image;
    REQUIRE(image.redraw(1) == 1);
    REQUIRE(image.redraw(1) == 0);

    cache.on_pressure(MemoryPressureLevel::warning);
    CHECK(lv_cache_get_size(LV_GLOBAL_DEFAULT()->img_cache, nullptr) == 0u);
    CHECK(image.redraw(2) >= 2);

    cache.on_pressure(MemoryPressureLevel::elevated);
    CHECK(image.redraw(2) == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Image cache: a memory warning empties it at once, not at the next poll",
                 "[image_cache]") {
    CacheOffAfter off;
    const uint32_t budget = helix::image_cache_budget_bytes(std::nullopt, kGoodTier);
    {
        helix::ImageCacheGovernor cache(budget);
        cache.on_pressure(MemoryPressureLevel::none);
        cache.watch(MemoryMonitor::instance());
        REQUIRE(helix::image_cache_max_bytes() == budget);

        // Below a warning nothing changes.
        helix::MemoryMonitorTestAccess::fire_warning(MemoryMonitor::instance(),
                                                     MemoryPressureLevel::elevated, "test",
                                                     MemoryStats{}, MemoryInfo{}, 0);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(helix::image_cache_max_bytes() == budget);

        helix::MemoryMonitorTestAccess::fire_warning(MemoryMonitor::instance(),
                                                     MemoryPressureLevel::critical, "test",
                                                     MemoryStats{}, MemoryInfo{}, 0);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(helix::image_cache_max_bytes() == 0u);
    }

    // A governor that is gone no longer answers the monitor.
    helix::apply_image_cache_bytes(budget);
    helix::MemoryMonitorTestAccess::fire_warning(MemoryMonitor::instance(),
                                                 MemoryPressureLevel::critical, "test",
                                                 MemoryStats{}, MemoryInfo{}, 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helix::image_cache_max_bytes() == budget);
}

// An image too large for the image cache still decodes and draws
//
// LVGL's LRU reports a reserve larger than the whole cache as TOO_LARGE before it
// evicts anything, so an oversized image can never be stored. The decoder must hand
// back the bitmap it decoded rather than discard it, or the image renders as nothing.
// Covered by patches/lvgl-image-cache-oversize-uncached.patch.

using namespace helix;

namespace {

/// Writes an ARGB8888 .bin whose decoded size is `w*h*4` bytes.
std::string make_bin(const std::string& name, int w, int h) {
    const std::string path = helix::test::unique_temp_file(name, "bin");
    std::vector<uint8_t> px(static_cast<size_t>(w) * h * 4, 0xA0);
    REQUIRE(write_lvgl_bin(path, w, h, LV_COLOR_FORMAT_ARGB8888, px.data(), px.size()));
    return path;
}

/// Opens `path` through LVGL and reports whether a bitmap came back, and whether it
/// was cached. `dsc.cache_entry` stays null when the image bypassed the cache.
struct OpenResult {
    lv_result_t res;
    bool has_bitmap;
    bool cached;
};

OpenResult open_via_lvgl(const std::string& path) {
    const std::string lvgl_path = "A:" + path;
    lv_image_decoder_dsc_t dsc;
    const lv_result_t res = lv_image_decoder_open(&dsc, lvgl_path.c_str(), nullptr);
    OpenResult out{res, res == LV_RESULT_OK && dsc.decoded != nullptr,
                   res == LV_RESULT_OK && dsc.cache_entry != nullptr};
    if (res == LV_RESULT_OK) {
        lv_image_decoder_close(&dsc);
    }
    return out;
}

/// Sizes the image cache for one test and puts it back on the way out. The shipping
/// default is 0, and a leaked non-zero size changes every later test in the shard.
struct ScopedImageCache {
    explicit ScopedImageCache(uint32_t bytes) {
        lv_image_cache_resize(bytes, false);
    }
    ~ScopedImageCache() {
        lv_image_cache_resize(0, true);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Image larger than the cache still decodes", "[image][cache]") {
    // 256x256 ARGB8888 = 256 KB decoded, against a 64 KB cache.
    const std::string big = make_bin("helix_oversize_big.bin", 256, 256);
    ScopedImageCache cache(64 * 1024);

    const OpenResult r = open_via_lvgl(big);

    CHECK(r.res == LV_RESULT_OK);
    CHECK(r.has_bitmap);
    // It cannot be stored, so it must have drawn from the uncached path.
    CHECK_FALSE(r.cached);

    std::filesystem::remove(big);
}

TEST_CASE_METHOD(LVGLTestFixture, "Image that fits the cache is cached", "[image][cache]") {
    // 64x64 ARGB8888 = 16 KB decoded, well inside the same 64 KB cache.
    const std::string small = make_bin("helix_oversize_small.bin", 64, 64);
    ScopedImageCache cache(64 * 1024);

    const OpenResult r = open_via_lvgl(small);

    CHECK(r.res == LV_RESULT_OK);
    CHECK(r.has_bitmap);
    CHECK(r.cached);

    std::filesystem::remove(small);
}

// write_lvgl_bin(): the header, the pixels, and a staging file per writer renamed into place.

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

TEST_CASE("Concurrent writers to one path do not interleave into a shared temp file",
          "[assets][image_writer][threading][960]") {
    // Two thumbnail workers can resolve to one output path, so each writer stages in its own file:
    // the result is exactly one writer's bytes, never a blend. Writers carry different bytes, and
    // the payload spans many write(2) calls or the race never shows. A regression net, not a proof.
    helix::test::ScopedTempDir dir("lvgl_writer_race");
    const std::string out_path = dir.file("contended.bin");

    constexpr int kWidth = 512;
    constexpr int kHeight = 512;
    constexpr size_t kPixelBytes = kWidth * kHeight * 4;
    constexpr int kWriters = 8;

    std::vector<std::thread> writers;
    writers.reserve(kWriters);
    for (int w = 0; w < kWriters; ++w) {
        writers.emplace_back([&, w] {
            // Each writer fills with its own distinct byte.
            std::vector<uint8_t> pixels(kPixelBytes, static_cast<uint8_t>(0x10 + w));
            for (int rep = 0; rep < 30; ++rep) {
                write_lvgl_bin(out_path, kWidth, kHeight,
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

namespace {

// Reads a pixel of either buffer as 8-bit RGB, the way the display would show it.
lv_color32_t pixel(const lv_draw_buf_t* buf, int32_t x, int32_t y) {
    const uint8_t* row = buf->data + static_cast<uint32_t>(y) * buf->header.stride;
    if (buf->header.cf == LV_COLOR_FORMAT_RGB565) {
        const uint16_t v = reinterpret_cast<const uint16_t*>(row)[x];
        return lv_color32_t{static_cast<uint8_t>((v & 0x1F) << 3),
                            static_cast<uint8_t>(((v >> 5) & 0x3F) << 2),
                            static_cast<uint8_t>((v >> 11) << 3), 255};
    }
    return reinterpret_cast<const lv_color32_t*>(row)[x];
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "gradient canvas: the XML widget's buffer is native and alpha-free",
                 "[gradient_canvas]") {
    // The detail view's backdrop size on an 800x480 panel. Every pixel is
    // opaque, so a native buffer costs half an ARGB8888 one on a 16-bit display.
    ui_gradient_canvas_register();
    lv_obj_t* img =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_gradient_canvas", nullptr));
    REQUIRE(img != nullptr);
    lv_obj_set_size(img, 512, 406);
    lv_obj_update_layout(img);

    const auto* buf = static_cast<const lv_draw_buf_t*>(lv_image_get_src(img));
    REQUIRE(buf != nullptr);
    CHECK(buf->header.w == 512);
    CHECK(buf->header.h == 406);
    CHECK(buf->header.cf == LV_COLOR_FORMAT_DEFAULT);
    CHECK(buf->data_size == lv_draw_buf_width_to_stride(512, LV_COLOR_FORMAT_DEFAULT) * 406u);

    // Dark theme: bright top-right, dark bottom-left.
    const lv_color32_t tr = pixel(buf, 511, 0), bl = pixel(buf, 0, 405);
    CHECK(tr.green > bl.green + 40);
}

TEST_CASE_METHOD(LVGLTestFixture, "gradient canvas: renders into an RGB565 buffer",
                 "[gradient_canvas]") {
    // A 16-bit display's native format, which host builds never pick on their own.
    constexpr int32_t W = 64, H = 48;
    lv_draw_buf_t* buf = lv_draw_buf_create(W, H, LV_COLOR_FORMAT_RGB565, 0);
    REQUIRE(buf != nullptr);
    helix::ui::gradient_canvas_render(buf, lv_color_make(200, 100, 50), lv_color_make(40, 160, 248),
                                      false);

    // 565 keeps the top 5/6/5 bits of each channel.
    const lv_color32_t tr = pixel(buf, W - 1, 0), bl = pixel(buf, 0, H - 1);
    CHECK(int(tr.red) == 200);
    CHECK(int(tr.green) == 100);
    CHECK(int(tr.blue) == 48);
    CHECK(int(bl.red) == 40);
    CHECK(int(bl.green) == 160);
    CHECK(int(bl.blue) == 248);

    lv_draw_buf_destroy(buf);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "gradient canvas: a resize the heap cannot fit leaves no freed buffer as the src",
                 "[gradient_canvas]") {
    ui_gradient_canvas_register();
    lv_obj_t* img =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_gradient_canvas", nullptr));
    REQUIRE(img != nullptr);
    const void* old_src = lv_image_get_src(img);
    REQUIRE(old_src != nullptr);

    lv_draw_buf_handlers_t* handlers = lv_draw_buf_get_handlers();
    auto* const orig_malloc = handlers->buf_malloc_cb;
    handlers->buf_malloc_cb = [](size_t, lv_color_format_t) -> void* { return nullptr; };
    lv_obj_set_size(img, 400, 300);
    lv_obj_update_layout(img);
    handlers->buf_malloc_cb = orig_malloc;

    // The old buffer is gone; an image still naming it reads freed memory on the next draw.
    CHECK(lv_image_get_src(img) != old_src);
    process_lvgl(30);
    lv_obj_delete(img);
}
