// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/core/update_queue.h"
#include "../../include/thumbnail_cache.h"
#include "../lvgl_test_fixture.h"
#include "test_helpers/unique_temp_dir.h"
#include "thumbnail_slot_pool.h"

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using helix::ThumbnailSlotPool;

namespace {

int g_live = 0;

int g_allocs = 0;

int g_fail_after = -1;

void* counting_alloc(size_t n) {
    if (g_fail_after == 0) {
        return nullptr;
    }
    if (g_fail_after > 0) {
        --g_fail_after;
    }
    ++g_live;
    ++g_allocs;
    return std::malloc(n);
}

void counting_free(void* p) {
    if (p) {
        --g_live;
    }
    std::free(p);
}

void reset_counts() {
    g_live = 0;
    g_allocs = 0;
    g_fail_after = -1;
}

} // namespace

// ThumbnailCache paths, disk pressure, stale and invalidated files, and save_raw_png

TEST_CASE("ThumbnailCache: unknown free space is not disk pressure", "[assets][cache]") {
    using P = ThumbnailCache::DiskPressure;
    constexpr size_t critical = 10, low = 50;
    CHECK(ThumbnailCache::classify_disk_pressure(std::nullopt, critical, low) == P::Normal);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{0}, critical, low) == P::Critical);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{9}, critical, low) == P::Critical);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{10}, critical, low) == P::Low);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{49}, critical, low) == P::Low);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{50}, critical, low) == P::Normal);
}

TEST_CASE("ThumbnailCache: a newer source or invalidate removes the cached PNG",
          "[assets][cache][invalidation]") {
    ThumbnailCache& cache = get_thumbnail_cache();
    const std::string source = "test_age_validation_" + helix::test::unique_suffix() + ".png";
    const std::string cache_path = cache.get_cache_path(source);
    const auto write = [](const std::string& path) {
        std::ofstream ofs(path, std::ios::binary);
        REQUIRE(ofs.good());
        ofs << "\x89PNG\r\n\x1a\n";
    };
    write(cache_path);

    // No source time, or an older source: the cached file stands.
    CHECK(ThumbnailCache::is_lvgl_path(cache.get_if_cached(source)));
    CHECK_FALSE(cache.get_if_cached(source, 0).empty());
    CHECK_FALSE(cache.get_if_cached(source, std::time(nullptr) - 3600).empty());
    // A newer source makes it stale, and it goes.
    CHECK(cache.get_if_cached(source, std::time(nullptr) + 3600).empty());
    CHECK_FALSE(std::filesystem::exists(cache_path));

    // invalidate() takes the scaled variants with the PNG.
    const std::string stem =
        cache.get_cache_dir() + "/" + std::filesystem::path(cache_path).stem().string();
    const std::string files[] = {cache_path, stem + "_120x120_RGB565.bin",
                                 stem + "_160x160_RGB565.bin"};
    for (const auto& file : files) {
        write(file);
    }
    CHECK(cache.invalidate(source) >= 1);
    for (const auto& file : files) {
        CAPTURE(file);
        CHECK_FALSE(std::filesystem::exists(file));
    }
}

TEST_CASE("ThumbnailCache save_raw_png stores, finds and invalidates a PNG",
          "[assets][cache][save_raw_png]") {
    ThumbnailCache& cache = get_thumbnail_cache();
    // A real 1x1 PNG.
    const std::vector<uint8_t> valid_png = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
        0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08,
        0xD7, 0x63, 0xF8, 0xFF, 0xFF, 0x3F, 0x00, 0x05, 0xFE, 0x02, 0xFE, 0xA3, 0x56, 0x4A,
        0x25, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

    const std::string id1 = "test_save_raw_1_" + helix::test::unique_suffix();
    const std::string id2 = "test_save_raw_2_" + helix::test::unique_suffix();
    const std::string path1 = cache.save_raw_png(helix::ThumbnailSource::Moonraker, id1, valid_png);
    const std::string path2 = cache.save_raw_png(helix::ThumbnailSource::Moonraker, id2, valid_png);
    REQUIRE(ThumbnailCache::is_lvgl_path(path1));
    REQUIRE(ThumbnailCache::is_lvgl_path(path2));
    REQUIRE(path1 != path2);

    std::ifstream ifs(path1.substr(2), std::ios::binary);
    const std::vector<uint8_t> read_back((std::istreambuf_iterator<char>(ifs)),
                                         std::istreambuf_iterator<char>());
    CHECK(read_back == valid_png);
    CHECK(cache.get_if_cached(id1) == path1);

    CHECK(cache.invalidate(id1) >= 1);
    CHECK_FALSE(std::filesystem::exists(path1.substr(2)));
    CHECK(std::filesystem::exists(path2.substr(2)));
    cache.invalidate(id2);
}

// ThumbnailCache callbacks always land on the LVGL main thread (#960, #1202).
//
// Callers hand ThumbnailCache callbacks that set LVGL image sources, so every
// result must arrive on the main thread whichever internal path produced it
// (#1202). Two of the four paths are non-obvious:
//
//   - `fetch_optimized()`'s download ERROR fires on an HttpExecutor worker,
//     while its download SUCCESS is already safe (it routes through
//     ThumbnailProcessor::deliver_result, which queue_update()s).
//   - ThumbnailProcessor's shutdown branches report `on_error` unmarshalled on
//     the calling thread, and `process_and_callback` converts that into a
//     *success* via the PNG fallback — so even a success could be delivered on
//     a worker.
//
// Both entry points therefore wrap the caller's callbacks once, at the
// boundary. These tests pin both halves of that contract: a background caller
// is marshalled, and a main-thread caller still gets the synchronous delivery
// it has today (a pre-scaled cache hit must not slip a frame).
//
// The null-api error path is used deliberately as the probe: it reaches the
// callback with no HTTP, no filesystem state and no worker pool, so the test is
// deterministic and fast while still exercising the real wrapper.

TEST_CASE_METHOD(LVGLTestFixture, "ThumbnailCache delivers every callback on the main thread",
                 "[assets][cache][threading][960][1202]") {
    ThumbnailCache cache;
    const std::thread::id main_id = std::this_thread::get_id();
    REQUIRE(helix::ui::is_main_thread());

    std::atomic<bool> fired{false};
    std::thread::id cb_thread{};
    // A null api reaches the error without HTTP, the filesystem or the processor pool.
    const auto probe = [&] {
        cache.fetch(nullptr, "does/not/exist/thumb.png", nullptr, [&](const std::string&) {
            cb_thread = std::this_thread::get_id();
            fired.store(true);
        });
    };

    std::thread worker(probe);
    worker.join();
    CHECK_FALSE(fired.load()); // not on the worker
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(fired.load());
    CHECK(cb_thread == main_id);

    // A main-thread caller is answered inline: a cache hit must not slip a frame.
    fired.store(false);
    probe();
    CHECK(fired.load());
}

TEST_CASE("slots are allocated as needed, capped, and reused once handed back",
          "[thumbnail][slots]") {
    reset_counts();
    {
        ThumbnailSlotPool pool(1000, 3, counting_alloc, counting_free);
        CHECK(pool.allocated() == 0); // nothing up front

        uint8_t* a = pool.acquire();
        uint8_t* b = pool.acquire();
        uint8_t* c = pool.acquire();
        REQUIRE(a);
        REQUIRE(b);
        REQUIRE(c);
        CHECK(std::set<uint8_t*>{a, b, c}.size() == 3);
        CHECK(pool.acquire() == nullptr); // the cap
        CHECK(g_allocs == 3);
        CHECK(pool.in_use() == 3);

        // Scrolling: one card leaves, another arrives, and gets the same buffer.
        pool.release(b);
        CHECK(pool.in_use() == 2);
        CHECK(pool.acquire() == b);
        CHECK(g_allocs == 3);
        pool.release(nullptr); // harmless
    }
    CHECK(g_live == 0); // the pool frees every slot it made
}

TEST_CASE("a slot allocation that fails yields no slot and is tried again later",
          "[thumbnail][slots]") {
    reset_counts();
    {
        ThumbnailSlotPool pool(1000, 2, counting_alloc, counting_free);
        g_fail_after = 0;
        CHECK(pool.acquire() == nullptr);
        CHECK(pool.allocated() == 0);
        g_fail_after = -1;
        CHECK(pool.acquire() != nullptr);
        CHECK(pool.allocated() == 1);
    }
    CHECK(g_live == 0);
}

TEST_CASE("trim frees the slots handed back and keeps those in use", "[thumbnail][slots]") {
    reset_counts();
    {
        ThumbnailSlotPool pool(1000, 4, counting_alloc, counting_free);
        uint8_t* a = pool.acquire();
        uint8_t* b = pool.acquire();
        uint8_t* c = pool.acquire();
        REQUIRE(c);
        pool.release(b);
        pool.release(c);
        pool.trim();
        CHECK(pool.allocated() == 1);
        CHECK(g_live == 1); // only a is still allocated

        // The pool grows again to its cap afterwards.
        CHECK(pool.acquire() != nullptr);
        CHECK(pool.acquire() != nullptr);
        CHECK(pool.acquire() != nullptr);
        CHECK(pool.acquire() == nullptr);
        pool.release(a);
    }
    CHECK(g_live == 0);
}
