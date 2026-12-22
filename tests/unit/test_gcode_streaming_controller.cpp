// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_layer_index.h"
#include "gcode_streaming_controller.h"
#include "helix_thread.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <unistd.h>
#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#endif

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;

namespace {

// Helper to create a temporary G-code file with test content
class TempGCodeFile {
  public:
    explicit TempGCodeFile(const std::string& content) {
        // Create temp file
        char temp_path[] = "/tmp/gcode_test_XXXXXX";
        int fd = mkstemp(temp_path);
        if (fd == -1) {
            throw std::runtime_error("Failed to create temp file");
        }
        close(fd);
        path_ = temp_path;

        // Write content
        std::ofstream out(path_);
        out << content;
        out.close();
    }

    ~TempGCodeFile() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

// Simple multi-layer G-code for testing
const std::string kSimple3LayerGcode = R"(
; Generated for testing
G28 ; Home all axes
G1 Z0.3 F1000 ; Move to first layer height
G1 X10 Y10 E1 F1500 ; Extrusion move layer 0
G1 X20 Y10 E2
G1 X20 Y20 E3
G1 X10 Y20 E4

G1 Z0.5 F1000 ; Layer 1
G1 X10 Y10 E5 ; Extrusion move layer 1
G1 X20 Y10 E6
G1 X20 Y20 E7

G1 Z0.7 F1000 ; Layer 2
G1 X15 Y15 E8 ; Extrusion move layer 2
G1 X25 Y15 E9
)";

// Build a file with `layers` layers of `moves_per_layer` extrusion moves each.
// Cache behaviour is only observable once the cached layer data is large
// relative to the cache budget: at 40 bytes per ToolpathSegment the fixtures
// above amount to a few hundred bytes, three orders of magnitude below the 1MB
// minimum budget, so nothing is ever evicted.
std::string make_dense_gcode(int layers, int moves_per_layer) {
    std::string gcode = "; dense test file\nG28\n";
    for (int layer = 0; layer < layers; ++layer) {
        gcode += "G1 Z" + std::to_string(0.2 * (layer + 1)) + " F1000\n";
        for (int i = 0; i < moves_per_layer; ++i) {
            gcode += "G1 X" + std::to_string(10 + i % 100) + " Y" +
                     std::to_string(10 + (i / 100) % 100) + " E" + std::to_string(i + 1) + "\n";
        }
    }
    return gcode;
}

} // namespace

TEST_CASE("GCodeStreamingController basic operations", "[gcode][streaming]") {
    TempGCodeFile temp_file(kSimple3LayerGcode);

    SECTION("opens and closes files correctly") {
        GCodeStreamingController controller;

        REQUIRE_FALSE(controller.is_open());
        REQUIRE(controller.get_layer_count() == 0);

        REQUIRE(controller.open_file(temp_file.path()));
        REQUIRE(controller.is_open());
        REQUIRE(controller.get_layer_count() == 3);

        controller.close();
        REQUIRE_FALSE(controller.is_open());
        REQUIRE(controller.get_layer_count() == 0);
    }

    SECTION("reports correct source name") {
        GCodeStreamingController controller;
        controller.open_file(temp_file.path());

        REQUIRE(controller.get_source_name() == temp_file.path());
    }

    SECTION("returns nullptr for invalid file") {
        GCodeStreamingController controller;
        REQUIRE_FALSE(controller.open_file("/nonexistent/path/file.gcode"));
        REQUIRE_FALSE(controller.is_open());
    }
}

TEST_CASE("GCodeStreamingController layer access", "[gcode][streaming]") {
    TempGCodeFile temp_file(kSimple3LayerGcode);
    GCodeStreamingController controller;
    REQUIRE(controller.open_file(temp_file.path()));

    const auto segments = controller.get_layer_segments(0);
    REQUIRE(segments != nullptr);
    CHECK(std::any_of(segments->begin(), segments->end(),
                      [](const auto& s) { return s.is_extrusion; }));
    CHECK(controller.is_layer_cached(0));
    CHECK(controller.get_layer_segments(999) == nullptr);

    const float heights[] = {0.3f, 0.5f, 0.7f};
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        CHECK(controller.get_layer_z(i) == Catch::Approx(heights[i]).epsilon(0.1));
        CHECK(controller.find_layer_at_z(heights[i]) == i);
    }
    CHECK(controller.find_layer_at_z(0.35f) == 0);
    CHECK(controller.find_layer_at_z(0.45f) == 1);
}

TEST_CASE("GCodeStreamingController cache budget, clearing and hit rate", "[gcode][streaming]") {
    TempGCodeFile temp_file(kSimple3LayerGcode);
    GCodeStreamingController controller(4 * 1024 * 1024);
    REQUIRE(controller.open_file(temp_file.path()));
    CHECK(controller.get_cache_budget() == 4 * 1024 * 1024);
    controller.set_cache_budget(100);
    CHECK(controller.get_cache_budget() >= GCodeStreamingController::kMinCacheBudget);

    // Prefetch loads count too. One run from layer 0 reaches all 3 layers, and syncing after
    // each call pins the number of runs (queued centers would coalesce).
    REQUIRE(controller.get_layer_count() == 3);
    REQUIRE(GCodeStreamingController::kDefaultPrefetchRadius + 1 >= 3);
    controller.get_layer_segments(0);    // miss 0
    controller.wait_for_prefetch_idle(); // hit 0, miss 1, miss 2
    controller.get_layer_segments(0);    // hit 0
    controller.wait_for_prefetch_idle(); // hit 0, hit 1, hit 2
    CHECK(controller.get_cache_hit_rate() == Catch::Approx(5.0f / 8.0f));

    // clear_cache() does not quiesce the worker, hence the syncs above.
    REQUIRE(controller.get_cache_memory_usage() > 0);
    controller.clear_cache();
    CHECK(controller.get_cache_memory_usage() == 0);
}

TEST_CASE("GCodeStreamingController prefetch loads the neighbors on its worker",
          "[gcode][streaming]") {
    std::string large_gcode = "; Test file\nG28\n";
    for (int layer = 0; layer < 20; ++layer) {
        large_gcode += "G1 Z" + std::to_string(0.2f + layer * 0.2f) + " F1000\n";
        large_gcode +=
            "G1 X" + std::to_string(10 + layer) + " Y10 E" + std::to_string(layer + 1) + " F1500\n";
    }
    TempGCodeFile temp_file(large_gcode);
    GCodeStreamingController controller;
    REQUIRE(controller.open_file(temp_file.path()));

    controller.get_layer_segments(10);
    REQUIRE(controller.is_layer_cached(10)); // the requested layer loads before returning
    controller.wait_for_prefetch_idle();
    CHECK(controller.is_layer_cached(9));
    CHECK(controller.is_layer_cached(11));
    CHECK_FALSE(controller.is_layer_cached(0));
    CHECK_FALSE(controller.is_layer_cached(19));

    controller.clear_cache();
    controller.prefetch_around(5, 2);
    controller.wait_for_prefetch_idle();
    for (size_t i = 3; i <= 7; ++i) {
        CAPTURE(i);
        CHECK(controller.is_layer_cached(i));
    }
}

TEST_CASE("GCodeStreamingController async open completes", "[gcode][streaming]") {
    TempGCodeFile temp_file(kSimple3LayerGcode);
    GCodeStreamingController controller;
    std::atomic<bool> completed{false};
    std::atomic<bool> success{false};

    controller.open_file_async(temp_file.path(), [&](bool result) {
        success.store(result);
        completed.store(true);
    });

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!completed.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(completed.load());
    REQUIRE(success.load());
    REQUIRE(controller.is_open());
    REQUIRE(controller.get_layer_count() == 3);
}

TEST_CASE("GCodeStreamingController memory pressure", "[gcode][streaming]") {
    TempGCodeFile temp_file(kSimple3LayerGcode);
    GCodeStreamingController controller;
    controller.open_file(temp_file.path());

    SECTION("respond_to_memory_pressure evicts down to the emergency budget") {
        // The explicit-budget constructor leaves adaptive mode off, so the
        // emergency budget is exactly half the cache budget rather than being
        // floored at adaptive_min_budget. Three dense layers overshoot that
        // half, which is what makes the eviction observable.
        TempGCodeFile dense_file(make_dense_gcode(3, 6000));
        GCodeStreamingController dense(GCodeStreamingController::kMinCacheBudget);
        REQUIRE(dense.open_file(dense_file.path()));
        REQUIRE(dense.get_layer_count() == 3);

        // no_prefetch keeps the background warmer out of the cache, so what is
        // resident is exactly what this section loaded.
        for (size_t i = 0; i < 3; ++i) {
            REQUIRE(dense.load_layer_segments_no_prefetch(i) != nullptr);
        }

        const size_t emergency_budget = dense.get_cache_budget() / 2;
        const size_t before = dense.get_cache_memory_usage();
        REQUIRE(before > emergency_budget);

        dense.respond_to_memory_pressure();

        const size_t after = dense.get_cache_memory_usage();
        CHECK(after < before);
        CHECK(after <= emergency_budget);
    }

    SECTION("adaptive cache keeps the cache usable and within budget") {
        controller.set_adaptive_cache(true);
        REQUIRE(controller.get_layer_segments(0) != nullptr);
        CHECK(controller.get_cache_memory_usage() > 0);
        CHECK(controller.get_cache_memory_usage() <= controller.get_cache_budget());
    }
}

// BackgroundGhostBuilder Tests

// Index cancellation
//
// close() and the destructor join an in-flight index build on the CALLING
// thread. On a Q2-class device indexing a large file runs for tens of
// seconds, so if the build cannot be stopped, backing out of a preview
// mid-index freezes the UI for the rest of the build (#1706). The progress
// callback is the stop signal: build_from_file polls it and unwinds.

namespace {

// A file spanning many progress-callback intervals. The tests below assert on
// what the build did (callbacks seen, result returned), never on wall-clock
// time, which a loaded box running sharded suites in parallel cannot promise.
class BigGCodeFile {
  public:
    explicit BigGCodeFile(uint64_t target_bytes) {
        char temp_path[] = "/tmp/gcode_cancel_test_XXXXXX";
        int fd = mkstemp(temp_path);
        if (fd == -1) {
            throw std::runtime_error("Failed to create temp file");
        }
        path_ = temp_path;

        // One block per layer: a marker, the Z move that starts the layer
        // (marker mode waits for it), then plain moves, ~0.5 MB. The line
        // count is what indexes the file; content only has to parse.
        std::string block = ";LAYER:block\nG1 Z0.400 F600\n";
        while (block.size() < 500 * 1024) {
            block += "G1 X100.000 Y100.000 E1.0000\n";
        }

        FILE* f = fdopen(fd, "w");
        if (!f) {
            close(fd);
            throw std::runtime_error("Failed to open temp file for writing");
        }
        uint64_t written = 0;
        while (written < target_bytes) {
            if (fwrite(block.data(), 1, block.size(), f) == 0) {
                fclose(f);
                throw std::runtime_error("Failed to write temp file");
            }
            written += block.size();
        }
        fclose(f);
    }

    ~BigGCodeFile() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

} // namespace

TEST_CASE("index build stops when the progress callback withdraws consent",
          "[gcode][streaming][cancel]") {
    BigGCodeFile file(20ull * 1024 * 1024);
    GCodeLayerIndex index;

    int full_calls = 0;
    REQUIRE(index.build_from_file(file.path(), [&](float) {
        ++full_calls;
        return true;
    }));
    REQUIRE(full_calls > 1);

    // The first false unwinds the build: no further callbacks, no further scanning.
    int cancelled_calls = 0;
    REQUIRE_FALSE(index.build_from_file(file.path(), [&](float) {
        ++cancelled_calls;
        return false;
    }));
    REQUIRE(cancelled_calls == 1);
}

TEST_CASE("close during async indexing cancels the build", "[gcode][streaming][cancel]") {
    BigGCodeFile file(200ull * 1024 * 1024);
    GCodeStreamingController controller;

    std::atomic<bool> completed{false};
    std::atomic<bool> result{true};
    controller.open_file_async(file.path(), [&](bool ok) {
        result.store(ok);
        completed.store(true);
    });

    while (!completed.load() && !controller.is_indexing()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    // Land the close a few percent into the build: early enough that most of
    // the work is still ahead, late enough that it is genuinely running.
    while (!completed.load() && controller.get_index_progress() < 0.05f) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    if (completed.load()) {
        SKIP("Build finished before the close could land; nothing to cancel");
    }

    // A close that waited out the build would see it succeed.
    controller.close();
    REQUIRE(completed.load());
    REQUIRE_FALSE(result.load());
}

TEST_CASE("a small file's scan reports no index rate", "[gcode][streaming][index_rate]") {
    // A 1KB scan is all fixed overhead, so its rate says nothing about the board,
    // and a board taught an underestimate would refuse previews it can afford.
    TempGCodeFile file(kSimple3LayerGcode);
    GCodeStreamingController controller;
    REQUIRE(controller.open_file(file.path()));
    CHECK(controller.index_throughput_mb_per_cpu_s() == 0.0);
}

namespace {
/// Enough lines that the index scan reports progress many times over.
std::string make_long_gcode() {
    std::string out = "G90\nM82\n";
    double e = 0.0;
    for (int layer = 0; layer < 50; ++layer) {
        out += "G1 Z" + std::to_string(0.2 * (layer + 1)) + "\n";
        for (int i = 0; i < 1000; ++i) {
            e += 0.01;
            out += "G1 X" + std::to_string(10 + i % 50) + " Y" + std::to_string(10 + i % 7) + " E" +
                   std::to_string(e) + "\n";
        }
    }
    return out;
}
} // namespace

TEST_CASE("a cost guard that refuses stops the index scan and says why",
          "[gcode][streaming][index_rate]") {
    TempGCodeFile file(make_long_gcode());
    GCodeStreamingController controller;
    int calls = 0;
    controller.set_index_cost_guard([&calls](float fraction, double cpu_s) {
        ++calls;
        CHECK(fraction > 0.0f);
        CHECK(cpu_s >= 0.0);
        return false;
    });
    CHECK_FALSE(controller.open_file(file.path()));
    CHECK(calls == 1);
    CHECK(controller.index_abandoned_for_cost());
}

TEST_CASE("a fresh scan clears an earlier cost abandonment", "[gcode][streaming][index_rate]") {
    TempGCodeFile file(make_long_gcode());
    GCodeStreamingController controller;
    bool refuse = true;
    controller.set_index_cost_guard([&refuse](float, double) { return !refuse; });
    CHECK_FALSE(controller.open_file(file.path()));
    REQUIRE(controller.index_abandoned_for_cost());
    refuse = false;
    REQUIRE(controller.open_file(file.path()));
    CHECK_FALSE(controller.index_abandoned_for_cost());
}

#ifdef __linux__
TEST_CASE("the index scan runs below the UI thread's priority",
          "[gcode][streaming][thread_priority]") {
    const int spawner = ::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)));
    if (spawner >= helix::kBackgroundThreadNice) {
        SKIP("the test runner itself already runs at nice " << spawner);
    }
    // Indexing a large print is a full pass over the file. On a printer's own
    // board it must yield to the UI and to Klipper whatever the launcher did.
    TempGCodeFile file(kSimple3LayerGcode);
    GCodeStreamingController controller;

    struct GateGuard {
        ~GateGuard() {
            GCodeStreamingController::index_worker_gate = nullptr;
        }
    } gate_guard;
    std::atomic<int> worker_nice{-100};
    GCodeStreamingController::index_worker_gate = [&] {
        worker_nice = ::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)));
    };

    std::promise<bool> done;
    auto done_future = done.get_future();
    controller.open_file_async(file.path(), [&](bool ok) { done.set_value(ok); });
    REQUIRE(done_future.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
    REQUIRE(done_future.get());

    CHECK(worker_nice.load() == helix::kBackgroundThreadNice);
}

#endif

TEST_CASE("close in the async launch window still cancels the build",
          "[gcode][streaming][cancel]") {
    // The window between open_file_async's std::async and the worker's first
    // instruction is real: a close() landing there arms
    // index_cancel_requested_ and blocks on the future, so if the worker
    // resets the flag as it starts, the caller asked to stop and the build
    // runs to completion anyway under it (#1706: backing out of a preview
    // must not freeze the UI for the rest of the build). The gate parks the
    // worker inside that window so the scheduling race is deterministic.
    BigGCodeFile file(20ull * 1024 * 1024);
    GCodeStreamingController controller;

    std::promise<void> parked_promise;
    auto parked = parked_promise.get_future();
    std::promise<void> release_promise;
    auto release = release_promise.get_future().share();

    // However the assertions below end, the gate must go back to null: a
    // parked gate would hang every later async open in this binary.
    struct GateGuard {
        ~GateGuard() {
            GCodeStreamingController::index_worker_gate = nullptr;
        }
    } gate_guard;
    GCodeStreamingController::index_worker_gate = [&] {
        parked_promise.set_value();
        release.wait_for(std::chrono::seconds(10));
    };

    std::atomic<bool> completed{false};
    std::atomic<bool> result{true};
    controller.open_file_async(file.path(), [&](bool ok) {
        result.store(ok);
        completed.store(true);
    });
    REQUIRE(parked.wait_for(std::chrono::seconds(10)) == std::future_status::ready);

    // The worker is parked before build_index: this close() lands in the
    // launch window and must not wait out a full build once it is let go.
    std::thread closer([&] { controller.close(); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    release_promise.set_value();
    closer.join();

    // A build that ran to completion under the close would report success.
    REQUIRE(completed.load());
    REQUIRE_FALSE(result.load());
}

TEST_CASE("open_file measures how fast this board scans the index",
          "[gcode][streaming][index_rate]") {
    // Big enough for the rate to be the scan's, not its fixed start-up cost.
    BigGCodeFile file(GCodeStreamingController::kMinRateSampleBytes + 1024 * 1024);
    GCodeStreamingController controller;
    CHECK(controller.index_throughput_mb_per_cpu_s() == 0.0);
    REQUIRE(controller.open_file(file.path()));
    const double rate = controller.index_throughput_mb_per_cpu_s();
    CHECK(rate > 0.0);
    CHECK(std::isfinite(rate));
}

TEST_CASE("a scan the cost guard stops still measures the share it read",
          "[gcode][streaming][index_rate]") {
    // Stopped halfway through 20MB: 10MB read, past the sample floor.
    BigGCodeFile file(20ull * 1024 * 1024);
    GCodeStreamingController controller;
    controller.set_index_cost_guard([](float fraction, double) { return fraction < 0.5f; });
    CHECK_FALSE(controller.open_file(file.path()));
    REQUIRE(controller.index_abandoned_for_cost());
    const double rate = controller.index_throughput_mb_per_cpu_s();
    CHECK(rate > 0.0);
    CHECK(std::isfinite(rate));
}
