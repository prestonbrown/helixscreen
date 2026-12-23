// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/gcode_layer_renderer_test_access.h"
#include "../test_helpers/streaming_test_sources.h"
#include "config.h"
#include "gcode_data_source.h"
#include "gcode_layer_cache.h"
#include "gcode_layer_renderer.h"
#include "gcode_streaming_config.h"
#include "gcode_streaming_controller.h"
#include "memory_utils.h"
#include "test_helpers/unique_temp_dir.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <memory>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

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
    // 5 kKb holds two layers of 50 segments.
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

namespace {

// Helper to create a temp file with content
class TempFile {
  public:
    explicit TempFile(const std::string& content) {
        path_ = helix::test::unique_temp_file("test_datasource", "gcode");
        std::ofstream file(path_);
        file << content;
    }

    ~TempFile() {
        std::remove(path_.c_str());
    }

    const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

const std::string kSampleGcode = R"(; Sample G-code
G28 ; Home
G1 Z10 F1000
G1 X50 Y50 F3000
G1 Z0.2
G1 X100 Y50 E10 F1500
G1 X100 Y100 E20
G1 X50 Y100 E30
G1 X50 Y50 E40
)";

} // namespace

TEST_CASE("FileDataSource reads a file whole, by range and by line, and moves",
          "[gcode][datasource]") {
    TempFile temp(kSampleGcode);
    FileDataSource source(temp.path());
    REQUIRE(source.is_valid());
    CHECK(source.file_size() == kSampleGcode.size());
    CHECK(source.source_name() == temp.path());
    CHECK(source.filepath() == temp.path());
    CHECK(source.supports_range_requests());

    const auto text = [](const std::vector<char>& d) { return std::string(d.begin(), d.end()); };
    CHECK(text(source.read_all()) == kSampleGcode);
    CHECK(text(source.read_range(10, 15)) == kSampleGcode.substr(10, 15));
    CHECK(source.read_range(kSampleGcode.size() - 10, 100).size() == 10);
    CHECK(source.read_range(kSampleGcode.size() + 100, 10).empty());
    CHECK(source.read_line(0) == std::optional<std::string>("; Sample G-code"));
    CHECK(source.read_line(kSampleGcode.find('\n') + 1) ==
          std::optional<std::string>("G28 ; Home"));

    FileDataSource moved(std::move(source));
    REQUIRE(moved.is_valid());
    CHECK_FALSE(source.is_valid()); // NOLINT - testing moved-from state
    CHECK(moved.read_range(0, 10).size() == 10);
}

TEST_CASE("MemoryDataSource reads its buffer, empty included", "[gcode][datasource]") {
    MemoryDataSource source(kSampleGcode, "test-gcode");
    REQUIRE(source.is_valid());
    CHECK(source.file_size() == kSampleGcode.size());
    CHECK(source.source_name() == "test-gcode");
    CHECK(source.supports_range_requests());
    const auto all = source.read_all();
    CHECK(std::string(all.begin(), all.end()) == kSampleGcode);
    const auto part = source.read_range(5, 10);
    CHECK(std::string(part.begin(), part.end()) == kSampleGcode.substr(5, 10));

    MemoryDataSource bytes(std::vector<char>{'H', 'e', 'l', 'l', 'o'});
    CHECK(bytes.file_size() == 5);
    CHECK(bytes.read_range(0, 5).size() == 5);

    MemoryDataSource empty("");
    CHECK(empty.is_valid());
    CHECK(empty.file_size() == 0);
    CHECK(empty.read_range(0, 10).empty());
    CHECK(empty.read_line(0) == std::optional<std::string>(""));
}

using namespace helix;

// Helper to create MemoryInfo with specific total RAM (in kKb)
static MemoryInfo make_mem(size_t total_kb, size_t available_kb = 0) {
    MemoryInfo mem;
    mem.total_kb = total_kb;
    mem.available_kb = available_kb;
    mem.free_kb = available_kb;
    return mem;
}

static constexpr size_t kKb = 1024;
static constexpr size_t kMb = 1024 * 1024;
static constexpr size_t kGbKb = 1024ULL * 1024; // 1GB in kKb

TEST_CASE("is_low_ram_device is the 2GB-and-under tier", "[gcode]") {
    const std::pair<size_t, bool> rows[] = {
        {1 * kGbKb, true},  {2 * kGbKb, true},  {2 * kGbKb + 1, false},
        {4 * kGbKb, false}, {8 * kGbKb, false}, {16 * kGbKb, false},
        {0, false}, // unknown
    };
    for (const auto& [total_kb, low] : rows) {
        CAPTURE(total_kb);
        CHECK(make_mem(total_kb).is_low_ram_device() == low);
    }
}

TEST_CASE("should_use_gcode_streaming: a file that does not fit the parse streams", "[gcode]") {
    // A low-RAM board gets a smaller share of available memory, a fit check and not a
    // force: a Pi 3B (856MB, ~600MB free) must load 3D for a Benchy. Unknown available
    // memory falls back to a 2MB rule.
    struct Row {
        size_t total_kb, available_kb, file;
        bool stream;
    };
    const Row rows[] = {
        {2 * kGbKb, 512 * kKb, 100 * kKb, false},
        {856 * 1024, 600 * 1024, 2970 * kKb, false},
        {856 * 1024, 600 * 1024, 45 * kMb, true},
        {856 * 1024, 200 * 1024, 2970 * kKb, true}, // memory collapsed
        {8 * kGbKb, 4 * kGbKb, 1 * kMb, false},
        {8 * kGbKb, 4 * kGbKb, 200 * kMb, true},
        {8 * kGbKb, 0, 1 * kMb, false},
        {8 * kGbKb, 0, 3 * kMb, true},
    };
    for (const auto& r : rows) {
        CAPTURE(r.total_kb, r.available_kb, r.file);
        CHECK(should_use_gcode_streaming(r.file, make_mem(r.total_kb, r.available_kb)) == r.stream);
    }
}

// A streamed layer whose read fails is retried, then skipped.
//
// The streaming controller reports a failed read as an empty layer, not a
// null one. Drawn as it stands, that leaves a permanent gap in the solid
// cache; retried forever, an unreadable layer would stall the build.

using namespace helix::gcode::test;

namespace {

constexpr int kPx = 240;
constexpr int kLayers = 10;
constexpr int kBad = 6;

/// Batches until the build reaches `top` or `max_batches` run out; returns
/// the last layer reached.
int build_to(GCodeLayerRenderer& r, int top, int max_batches) {
    int done = -1;
    for (int i = 0; i < max_batches && done < top; ++i) {
        done = GCodeLayerRendererTestAccess::render_solid_batch(r, done + 1, top, kPx, kPx);
    }
    return done;
}

void configure(GCodeLayerRenderer& r, GCodeStreamingController& c) {
    r.set_streaming_controller(&c);
    r.set_ghost_mode(false);
    r.set_canvas_size(kPx, kPx);
    r.auto_fit();
    GCodeLayerRendererTestAccess::pin_layers_per_frame(r, 100);
}

/// The cache pixels under layer `kBad`'s wall midpoints, drawn on top.
std::vector<uint32_t> bad_layer_pixels(GCodeLayerRenderer& r, float z) {
    std::vector<uint32_t> px;
    for (const glm::vec2 m :
         {glm::vec2(30, 20), glm::vec2(40, 30), glm::vec2(30, 40), glm::vec2(20, 30)}) {
        const glm::ivec2 s = r.project_to_screen(m.x, m.y, z);
        px.push_back(GCodeLayerRendererTestAccess::cache_pixel(r, s.x, s.y));
    }
    return px;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "streaming: a layer whose read fails once is drawn on retry",
                 "[gcode][streaming][layer_renderer]") {
    std::vector<size_t> starts;
    TempGCode file(make_tower_text(kLayers, starts));

    GCodeStreamingController good;
    REQUIRE(good.open_source(std::make_unique<FileDataSource>(file.path())));
    GCodeLayerRenderer reference;
    configure(reference, good);
    REQUIRE(build_to(reference, kBad, 8) == kBad);
    const auto want = bad_layer_pixels(reference, good.get_layer_z(kBad));
    int painted = 0;
    for (uint32_t p : want) {
        painted += (p >> 24) != 0 ? 1 : 0;
    }
    REQUIRE(painted >= 2); // the probe lands on the layer's walls

    // Only the first read at or past layer 6's bytes fails.
    GCodeStreamingController flaky;
    REQUIRE(flaky.open_source(std::make_unique<FailingSource>(file.path(), starts[kBad], 1)));
    GCodeLayerRenderer r;
    configure(r, flaky);
    REQUIRE(build_to(r, kBad, 8) == kBad);
    REQUIRE(bad_layer_pixels(r, flaky.get_layer_z(kBad)) == want);
}

namespace {

class TempGCodeFile {
  public:
    explicit TempGCodeFile(const std::string& content) {
        char temp_path[] = "/tmp/gcode_ui_test_XXXXXX";
        int fd = mkstemp(temp_path);
        if (fd == -1) {
            throw std::runtime_error("Failed to create temp file");
        }
        close(fd);
        path_ = temp_path;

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

// 4 layers: Z=0.3, 0.5, 0.7, 0.9
const std::string kMultiLayerGcode = R"(
G28
G1 Z0.3 F1000
G1 X10 Y10 E1 F1500
G1 X20 Y10 E2
G1 X20 Y20 E3

G1 Z0.5 F1000
G1 X10 Y10 E4
G1 X20 Y10 E5
G1 X20 Y20 E6

G1 Z0.7 F1000
G1 X15 Y15 E7
G1 X25 Y15 E8

G1 Z0.9 F1000
G1 X10 Y10 E9
G1 X20 Y20 E10
)";

} // namespace

TEST_CASE("GCodeLayerRenderer switches from a parsed file to streaming and back",
          "[gcode][streaming][renderer]") {
    TempGCodeFile temp_file(kMultiLayerGcode);
    GCodeLayerRenderer renderer;
    CHECK_FALSE(renderer.is_streaming());
    CHECK(renderer.get_gcode() == nullptr);
    CHECK(renderer.get_streaming_controller() == nullptr);
    CHECK(renderer.get_layer_count() == 0);

    GCodeStreamingController controller;
    REQUIRE(controller.open_file(temp_file.path()));
    renderer.set_streaming_controller(&controller);
    REQUIRE(renderer.is_streaming());
    CHECK(renderer.get_streaming_controller() == &controller);
    CHECK(renderer.get_gcode() == nullptr);
    REQUIRE(renderer.get_layer_count() == 4);
    CHECK(controller.get_layer_count() == 4);

    renderer.set_current_layer(100);
    CHECK(renderer.get_current_layer() == 3);
    renderer.set_current_layer(-5);
    CHECK(renderer.get_current_layer() == 0);
    renderer.set_current_layer(1);
    CHECK(renderer.get_current_layer() == 1);

    const auto info = renderer.get_layer_info(); // loads the layer from the controller
    CHECK(info.layer_number == 1);
    CHECK(info.z_height == Catch::Approx(0.5f).epsilon(0.1));
    CHECK(info.segment_count > 0);

    GCodeParser parser;
    std::ifstream file(temp_file.path());
    std::string line;
    while (std::getline(file, line)) {
        parser.parse_line(line);
    }
    const auto gcode = parser.finalize();
    renderer.set_gcode(&gcode);
    CHECK_FALSE(renderer.is_streaming());
    CHECK(renderer.get_gcode() == &gcode);
    CHECK(renderer.get_streaming_controller() == nullptr);
}

namespace {

static constexpr size_t kMb = 1024 * 1024;

template <typename T> struct ScopedConfigValue {
    const char* key;
    T original;
    ScopedConfigValue(const char* k, T value)
        : key(k), original(helix::Config::get_instance()->get<T>(k, T{})) {
        helix::Config::get_instance()->set<T>(key, value);
    }
    ~ScopedConfigValue() {
        helix::Config::get_instance()->set<T>(key, original);
    }
};

} // namespace

TEST_CASE("force_streaming in the streaming section forces streaming mode", "[gcode][streaming]") {
    ScopedConfigValue<std::string> mode("/gcode_viewer/streaming_mode", "auto");
    ScopedConfigValue<bool> force("/streaming/force_streaming", true);
    CHECK(get_gcode_streaming_mode() == GCodeStreamingMode::ON);
}

TEST_CASE("threshold_mb streams files above it even when RAM would allow a full load",
          "[gcode][streaming]") {
    ScopedConfigValue<int> threshold("/streaming/threshold_mb", 2);
    auto mem = make_mem(8 * kGbKb, 4 * kGbKb); // RAM alone would full-load ~109MB
    CHECK(should_use_gcode_streaming(3 * kMb, mem));
    CHECK_FALSE(should_use_gcode_streaming(1 * kMb, mem));
}
