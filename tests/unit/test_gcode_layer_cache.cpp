// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_layer_cache.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
using Catch::Approx;

namespace {

// Helper to create test segments
std::vector<ToolpathSegment> make_test_segments(size_t count) {
    std::vector<ToolpathSegment> segs;
    segs.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        ToolpathSegment s;
        s.start = glm::vec3(i * 1.0f, 0, 0);
        s.end = glm::vec3(i * 1.0f + 1.0f, 0, 0);
        s.is_extrusion = true;
        segs.push_back(s);
    }
    return segs;
}

// Loader that creates segments on demand
auto test_loader(size_t segments_per_layer) {
    return
        [segments_per_layer](size_t layer_index) { return make_test_segments(segments_per_layer); };
}

// Loader that tracks which layers were loaded
auto tracking_loader(std::vector<size_t>& loaded_layers, size_t segments_per_layer) {
    return [&loaded_layers, segments_per_layer](size_t layer_index) {
        loaded_layers.push_back(layer_index);
        return make_test_segments(segments_per_layer);
    };
}

} // namespace

TEST_CASE("GCodeLayerCache loads, hits, evicts the oldest, resizes and clears", "[gcode][cache]") {
    // 5 KB holds two layers of 50 segments.
    GCodeLayerCache cache(5 * 1024);
    std::vector<size_t> loaded;
    const auto load = [&](size_t layer) {
        return cache.get_or_load(layer, tracking_loader(loaded, 50));
    };
    REQUIRE(cache.cached_layer_count() == 0);
    REQUIRE(cache.memory_usage_bytes() == 0);

    auto miss = load(0);
    REQUIRE(miss.segments != nullptr);
    CHECK_FALSE(miss.was_hit);
    CHECK_FALSE(miss.load_failed);
    CHECK(miss.segments->size() == 50);
    const size_t one_layer = cache.memory_usage_bytes();
    CHECK(one_layer > 0);
    load(1);
    CHECK(cache.memory_usage_bytes() > one_layer);

    CHECK(load(0).was_hit); // touched, so 1 is now the oldest
    load(2);
    CHECK(cache.is_cached(0));
    CHECK_FALSE(cache.is_cached(1));
    CHECK(cache.is_cached(2));
    auto [hits, misses] = cache.hit_stats();
    CHECK(hits == 1);
    CHECK(misses == 3);
    CHECK(cache.hit_rate() == Approx(0.25f));

    CHECK(cache.evict(0));
    CHECK_FALSE(cache.is_cached(0));
    CHECK_FALSE(cache.evict(999));

    REQUIRE(cache.insert(5, make_test_segments(20)));
    CHECK(load(5).segments->size() == 20);
    CHECK_FALSE(cache.insert(9, make_test_segments(10000))); // over the whole budget
    CHECK_FALSE(cache.is_cached(9));

    cache.set_memory_budget(2 * 1024);
    CHECK(cache.memory_usage_bytes() <= 2 * 1024);
    CHECK(cache.cached_layer_count() < 2);

    cache.clear();
    CHECK(cache.memory_usage_bytes() == 0);
    CHECK(cache.cached_layer_count() == 0);
}

TEST_CASE("GCodeLayerCache prefetch loads the missing layers around a center", "[gcode][cache]") {
    struct Row {
        size_t center, radius, max_layer;
        std::vector<size_t> loaded;
    };
    const Row rows[] = {
        {20, 2, 100, {18, 19, 20, 21, 22}},
        {2, 5, 4, {0, 1, 2, 3, 4}}, // not beyond max_layer
        {5, 1, 100, {4, 6}},        // 5 is already cached
    };
    for (const auto& r : rows) {
        CAPTURE(r.center, r.max_layer);
        GCodeLayerCache cache(100 * 1024);
        std::vector<size_t> loaded;
        cache.get_or_load(5, test_loader(20));
        cache.prefetch(r.center, r.radius, tracking_loader(loaded, 20), r.max_layer);
        std::sort(loaded.begin(), loaded.end());
        CHECK(loaded == r.loaded);
    }
}

TEST_CASE("GCodeLayerCache holds a requested layer larger than its budget alone",
          "[gcode][cache]") {
    // A single layer can outgrow a small board's whole budget (an 81k-segment
    // multiboard layer against the CC1's 2MB). A caller that needs it must get it,
    // and must not pay a fresh parse each time it asks: the renderer re-requests
    // the current layer every frame until it has it.
    GCodeLayerCache cache(5 * 1024);
    std::vector<size_t> loaded;

    cache.get_or_load(1, tracking_loader(loaded, 50));
    REQUIRE(cache.is_cached(1));

    auto first = cache.get_or_load(7, tracking_loader(loaded, 1000));
    REQUIRE(first.segments);
    CHECK_FALSE(first.load_failed);
    CHECK(first.segments->size() == 1000);

    auto second = cache.get_or_load(7, tracking_loader(loaded, 1000));
    REQUIRE(second.segments);
    CHECK(second.was_hit);
    CHECK(std::count(loaded.begin(), loaded.end(), size_t{7}) == 1);

    // It sits alone: everything else made way for it.
    CHECK_FALSE(cache.is_cached(1));

    // And it is evicted like any other layer once a normal one needs the room.
    cache.get_or_load(2, tracking_loader(loaded, 50));
    CHECK_FALSE(cache.is_cached(7));
    CHECK(cache.is_cached(2));
    CHECK(cache.memory_usage_bytes() <= cache.memory_budget_bytes());
}

TEST_CASE("GCodeLayerCache adaptive mode sizes its budget at once and sheds under pressure",
          "[gcode][cache]") {
    GCodeLayerCache cache(100 * 1024);
    for (size_t i = 0; i < 10; ++i) {
        cache.get_or_load(i, test_loader(50));
    }
    const size_t before = cache.cached_layer_count();
    cache.respond_to_pressure(0.1f); // to 10% of budget
    CHECK(cache.cached_layer_count() < before);

    REQUIRE_FALSE(cache.is_adaptive_mode());
    // Bounds one value wide: whatever memory the host reports, the budget is that value.
    const size_t forced = 200u * 1024 * 1024;
    cache.set_adaptive_mode(true, 15, forced, forced);
    CHECK(cache.is_adaptive_mode());
    CHECK(cache.memory_budget_bytes() == forced);

    cache.check_memory_pressure();
    CHECK(cache.ms_since_last_pressure_check() < 100);
}

TEST_CASE("GCodeLayerCache adapts below 1GB-class total RAM", "[gcode][cache]") {
    struct Case {
        size_t total_mb;
        bool want;
    };
    const Case cases[] = {
        {0, true},    // total unreadable
        {110, true},  // AD5M
        {300, true},  // 256-448MB normal tier
        {470, true},  // AD5X
        {487, true},  // QIDI Q2
        {767, true},  //
        {768, false}, // the line
        {906, false}, // 1GB Raspberry Pi
        {3800, false},
    };
    for (const auto& c : cases) {
        INFO("total=" << c.total_mb << "MB");
        CHECK(GCodeLayerCache::adaptive_for_total_ram_kb(c.total_mb * 1024) == c.want);
    }
}

TEST_CASE("GCodeLayerCache survives concurrent reads and evictions",
          "[gcode][cache][thread][slow]") {
    GCodeLayerCache cache(20 * 1024); // about four of the 20 layers
    std::atomic<bool> stop{false};
    std::vector<std::thread> threads;
    for (int i = 0; i < 5; ++i) {
        threads.emplace_back([&cache, &stop]() {
            while (!stop.load()) {
                cache.get_or_load(rand() % 20, test_loader(20));
            }
        });
    }
    threads.emplace_back([&cache, &stop]() {
        while (!stop.load()) {
            cache.evict(rand() % 20);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    stop.store(true);
    for (auto& t : threads) {
        t.join();
    }

    CHECK(cache.memory_usage_bytes() <= cache.memory_budget_bytes());
    for (size_t layer = 0; layer < 20; ++layer) {
        const auto result = cache.get_or_load(layer, test_loader(20));
        REQUIRE(result.segments);
        CHECK(result.segments->size() == 20);
    }
}

// loader() runs outside the cache lock: work on layer A must never delay work on layer B.
// The main thread reaches the cache from render() and from touch hit-testing.

namespace {

// Loader that blocks for a fixed duration, simulating a slow seek + parse.
auto slow_loader(std::chrono::milliseconds delay, size_t segments_per_layer,
                 std::atomic<bool>* entered = nullptr) {
    return [delay, segments_per_layer, entered](size_t /*layer_index*/) {
        if (entered) {
            entered->store(true);
        }
        std::this_thread::sleep_for(delay);
        return make_test_segments(segments_per_layer);
    };
}

constexpr auto kSlowLoad = std::chrono::milliseconds(400);

// Generous enough to absorb CI scheduling noise while still being far below
// kSlowLoad — a blocking clear produces ~kSlowLoad, a non-blocking one ~0.
constexpr auto kMustNotBlock = std::chrono::milliseconds(150);

} // namespace

TEST_CASE("GCodeLayerCache does not serialise independent layers",
          "[gcode][cache][threading][slow]") {
    GCodeLayerCache cache(1024 * 1024);

    SECTION("a cached layer stays reachable while another layer is loading") {
        // Layer 1 is already resident, so this lookup does zero I/O and its only
        // possible source of delay is lock contention.
        REQUIRE(cache.insert(1, make_test_segments(10)));

        std::atomic<bool> slow_started{false};
        std::thread loader_thread(
            [&] { cache.get_or_load(0, slow_loader(kSlowLoad, 10, &slow_started)); });

        while (!slow_started.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        const auto start = std::chrono::steady_clock::now();
        auto hit = cache.get_or_load(1, test_loader(10));
        const auto elapsed = std::chrono::steady_clock::now() - start;

        loader_thread.join();

        REQUIRE(hit.was_hit);
        REQUIRE(hit.segments != nullptr);
        CHECK(elapsed < kMustNotBlock);
    }

    SECTION("two different layers load concurrently, not back to back") {
        std::atomic<bool> first_started{false};

        const auto start = std::chrono::steady_clock::now();
        std::thread a([&] { cache.get_or_load(0, slow_loader(kSlowLoad, 10, &first_started)); });

        while (!first_started.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        std::thread b([&] { cache.get_or_load(1, slow_loader(kSlowLoad, 10)); });
        a.join();
        b.join();
        const auto elapsed = std::chrono::steady_clock::now() - start;

        // Serialised: ~2x kSlowLoad. Overlapped: ~1x. Anything under 1.5x proves
        // the second load was not waiting on the first one's lock.
        CHECK(elapsed < kSlowLoad * 3 / 2);
        REQUIRE(cache.is_cached(0));
        REQUIRE(cache.is_cached(1));
    }
}

TEST_CASE("GCodeLayerCache try_get never loads", "[gcode][cache][threading][slow]") {
    // try_get takes no loader, so a miss is reported rather than filled.
    GCodeLayerCache cache(1024 * 1024);
    REQUIRE(cache.try_get(7) == nullptr);
    REQUIRE_FALSE(cache.is_cached(7));
    REQUIRE(cache.insert(3, make_test_segments(12)));
    auto segments = cache.try_get(3);
    REQUIRE(segments != nullptr);
    CHECK(segments->size() == 12);
}

TEST_CASE("GCodeLayerCache clear waits for in-flight loads", "[gcode][cache][threading][slow]") {
    // Callers destroy the data source right after clear() (see
    // GCodeStreamingController::close()). A loader closure captures that source,
    // so clear() returning while a load is still running would leave the loader
    // reading a freed file. loader() runs without the lock, so only the
    // explicit drain guarantees this, and this pins it.
    GCodeLayerCache cache(1024 * 1024);

    std::atomic<bool> load_running{false};
    std::atomic<bool> load_finished{false};

    std::thread loader_thread([&] {
        cache.get_or_load(0, [&](size_t) {
            load_running.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            load_finished.store(true);
            return make_test_segments(10);
        });
    });

    while (!load_running.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    cache.clear();

    // The load must have completed before clear() returned.
    CHECK(load_finished.load());

    loader_thread.join();
}

TEST_CASE("GCodeLayerCache coalesces concurrent loads of one layer",
          "[gcode][cache][threading][slow]") {
    GCodeLayerCache cache(1024 * 1024);

    // Dropping the lock around loader() must not turn N concurrent requests for
    // the same layer into N duplicate parses — that would trade a stall for
    // wasted I/O on exactly the devices this is meant to help.
    std::atomic<int> load_count{0};
    auto counting_slow_loader = [&load_count](size_t /*layer_index*/) {
        load_count.fetch_add(1);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        return make_test_segments(10);
    };

    std::atomic<int> loaded{0}; // Catch2 assertions are not thread-safe
    std::vector<std::thread> threads;
    threads.reserve(4);
    for (int i = 0; i < 4; ++i) {
        threads.emplace_back([&] {
            auto result = cache.get_or_load(0, counting_slow_loader);
            loaded += result.segments != nullptr;
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    CHECK(loaded.load() == 4);
    CHECK(load_count.load() == 1);
    REQUIRE(cache.is_cached(0));
}
