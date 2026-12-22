// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_thumbnail_cache_main_thread_delivery.cpp
 * @brief ThumbnailCache callbacks always land on the LVGL main thread (#960, #1202).
 *
 * Callers hand ThumbnailCache callbacks that set LVGL image sources, so every
 * result must arrive on the main thread whichever internal path produced it
 * (#1202). Two of the four paths are non-obvious:
 *
 *   - `fetch_optimized()`'s download ERROR fires on an HttpExecutor worker,
 *     while its download SUCCESS is already safe (it routes through
 *     ThumbnailProcessor::deliver_result, which queue_update()s).
 *   - ThumbnailProcessor's shutdown branches report `on_error` unmarshalled on
 *     the calling thread, and `process_and_callback` converts that into a
 *     *success* via the PNG fallback — so even a success could be delivered on
 *     a worker.
 *
 * Both entry points therefore wrap the caller's callbacks once, at the
 * boundary. These tests pin both halves of that contract: a background caller
 * is marshalled, and a main-thread caller still gets the synchronous delivery
 * it has today (a pre-scaled cache hit must not slip a frame).
 *
 * The null-api error path is used deliberately as the probe: it reaches the
 * callback with no HTTP, no filesystem state and no worker pool, so the test is
 * deterministic and fast while still exercising the real wrapper.
 */

#include "../../include/core/update_queue.h"
#include "../../include/thumbnail_cache.h"
#include "../lvgl_test_fixture.h"

#include <atomic>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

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
