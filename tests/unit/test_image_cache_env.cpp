// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_work_counter.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/memory_monitor_test_access.h"
#include "core/update_queue.h"
#include "image_cache_env.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/core/lv_global.h" // img_cache: no public reader of its size

#include <cstring>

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
const MemoryInfo kNormalTier = board_with_total_kb(400 * 1024);
const MemoryInfo kConstrainedTier = board_with_total_kb(200 * 1024);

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

TEST_CASE("HELIX_IMAGE_CACHE_KB sizes the image cache up to its 64 MB cap", "[image_cache]") {
    CHECK(helix::image_cache_bytes(0) == 0u);
    CHECK(helix::image_cache_bytes(-5) == 0u);
    CHECK(helix::image_cache_bytes(2048) == 2048u * 1024u);
    CHECK(helix::image_cache_bytes(helix::kImageCacheMaxKb) == 65536u * 1024u);
    CHECK(helix::image_cache_bytes(helix::kImageCacheMaxKb + 1) == 65536u * 1024u);
    // Past 4194303 KB the byte count wraps a uint32_t: 4194304 KB would read as an empty cache.
    CHECK(helix::image_cache_bytes(4194304) == 65536u * 1024u);
}

TEST_CASE("Only a good-tier board gets an image cache unless HELIX_IMAGE_CACHE_KB names one",
          "[image_cache]") {
    CHECK(helix::image_cache_budget_bytes(std::nullopt, kGoodTier) == 8192u * 1024u);
    CHECK(helix::image_cache_budget_bytes(std::nullopt, kNormalTier) == 0u);
    CHECK(helix::image_cache_budget_bytes(std::nullopt, kConstrainedTier) == 0u);
    // The variable wins in both directions: the K1 hook's 2 MB, and 0 to turn it off.
    CHECK(helix::image_cache_budget_bytes(2048L, kConstrainedTier) == 2048u * 1024u);
    CHECK(helix::image_cache_budget_bytes(0L, kGoodTier) == 0u);
}

TEST_CASE("The image cache holds its budget until memory pressure reaches a warning",
          "[image_cache]") {
    const uint32_t budget = 8192u * 1024u;
    CHECK(helix::image_cache_bytes_at(budget, MemoryPressureLevel::none) == budget);
    CHECK(helix::image_cache_bytes_at(budget, MemoryPressureLevel::elevated) == budget);
    CHECK(helix::image_cache_bytes_at(budget, MemoryPressureLevel::warning) == 0u);
    CHECK(helix::image_cache_bytes_at(budget, MemoryPressureLevel::critical) == 0u);
}

TEST_CASE_METHOD(LVGLTestFixture, "Image cache: a good-tier board decodes a redrawn image once",
                 "[image_cache]") {
    CacheOffAfter off;
    helix::ImageCacheGovernor cache(helix::image_cache_budget_bytes(std::nullopt, kGoodTier));
    cache.on_pressure(MemoryPressureLevel::none);
    DrawnImage image;

    CHECK(image.redraw(3) == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "Image cache: a low-tier board decodes the image on every redraw",
                 "[image_cache]") {
    CacheOffAfter off;
    helix::ImageCacheGovernor cache(
        helix::image_cache_budget_bytes(std::nullopt, kConstrainedTier));
    cache.on_pressure(MemoryPressureLevel::none);
    DrawnImage image;

    CHECK(image.redraw(3) >= 3);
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
