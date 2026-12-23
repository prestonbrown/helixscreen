// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "memory_monitor.h"

#ifdef __linux__
#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/memory_monitor_test_access.h"
#include "../test_helpers/thread_wakes.h"
#include "core/update_queue.h"
#endif

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("MemoryThresholds scale with RAM, above each tier's floor", "[memory_monitor]") {
    struct Row {
        const char* board;
        size_t total_kb, warn_kb, critical_kb, growth_kb, trim_bytes;
    };
    const size_t small = kHeapTrimFreeThresholdConstrainedBytes;
    const size_t large = kHeapTrimFreeThresholdBytes;
    // A constrained board's free arena never reaches the large-host trim threshold.
    REQUIRE(small < large);
    const Row rows[] = {
        {"64MB, constrained floors", 65536, 30720, 40960, 1966, small},
        {"AD5M 110MB", 112640, 33792, 56320, 3379, small},
        {"200MB", 204800, 61440, 102400, 6144, small},
        {"256MB, normal floors", 262144, 122880, 184320, 3072, large},
        {"400MB", 409600, 163840, 204800, 3072, large},
        {"448MB, good floors", 458752, 184320, 235520, 5120, large},
        // AD5X is 512MB physically and reports about 473MB: good tier, not normal.
        {"AD5X 473MB", 484352, 184320, 242176, 5120, large},
        {"512MB", 524288, 184320, 262144, 5120, large},
        {"2GB", 2097152, 629145, 1048576, 5120, large},
    };
    for (const auto& r : rows) {
        INFO(r.board);
        MemoryInfo info;
        info.total_kb = r.total_kb;
        info.available_kb = r.total_kb / 2;
        const auto t = MemoryThresholds::for_device(info);
        CHECK(t.warn_rss_kb == r.warn_kb);
        CHECK(t.critical_rss_kb == r.critical_kb);
        CHECK(t.growth_5min_kb == r.growth_kb);
        CHECK(t.heap_trim_free_bytes == r.trim_bytes);
        // Hysteresis: clear at 90% of a RSS trigger, 110% of an available one.
        CHECK(t.clear_warn_rss_kb == t.warn_rss_kb * 90 / 100);
        CHECK(t.clear_critical_rss_kb == t.critical_rss_kb * 90 / 100);
        CHECK(t.clear_warn_available_kb == t.warn_available_kb * 110 / 100);
        CHECK(t.clear_critical_available_kb == t.critical_available_kb * 110 / 100);
    }

    MemoryInfo ad5m;
    ad5m.total_kb = 112640;
    CHECK(MemoryThresholds::for_device(ad5m).warn_available_kb == 15 * 1024);
    CHECK(MemoryThresholds::for_device(ad5m).critical_available_kb == 8 * 1024);
}

// Boards by total RAM. A 2GB board warns at 629145kB of RSS or 49152kB free, is critical at
// 1048576kB or 24576kB, and clears at 566230, 943718, 54067 and 27033.
TEST_CASE("assess_memory_pressure lands on a level and names its cause", "[memory_monitor][2215]") {
    using L = MemoryPressureLevel;
    using C = MemoryPressureCause;
    constexpr size_t G = 2048 * 1024, AD5X = 473 * 1024, AD5M = 114 * 1024, K1 = 209 * 1024;
    constexpr size_t kPi = 415 * 1024, kTight = 117232;
    constexpr size_t kFree = 1500 * 1024;

    struct Row {
        const char* name;
        size_t total_kb, rss_kb, available_kb;
        int64_t growth_kb;
        uint32_t sustained_secs;
        L before, level;
        C cause;
    };
    const Row rows[] = {
        {"healthy", G, 10240, kFree, 0, 0, L::none, L::none, C::none},
        {"no stats at all", 0, 0, 0, 0, 0, L::none, L::none, C::none},
        {"RSS over warn", G, 630169, kFree, 0, 0, L::none, L::warning, C::rss_warning},
        {"RSS over critical", G, 1049600, kFree, 0, 0, L::none, L::critical, C::rss_critical},
        {"free in the warning band", G, 51200, 36864, 0, 0, L::none, L::warning,
         C::available_warning},
        {"free critical", G, 51200, 10240, 0, 0, L::none, L::critical, C::available_critical},
        {"the worse band wins", G, 630169, 23552, 0, 0, L::none, L::critical,
         C::available_critical},

        // Hysteresis: a level holds until the reading is past its clear threshold.
        {"RSS warning held", G, 597687, kFree, 0, 0, L::warning, L::warning, C::hysteresis},
        {"RSS critical held", G, 996147, kFree, 0, 0, L::critical, L::critical, C::hysteresis},
        {"RSS warning clears", G, 565206, kFree, 0, 0, L::warning, L::none, C::none},
        {"RSS critical eases to warning", G, 942694, kFree, 0, 0, L::critical, L::warning,
         C::rss_warning},
        {"RSS critical straight to none", G, 565206, kFree, 0, 0, L::critical, L::none, C::none},
        {"free warning held", G, 51200, 51609, 0, 0, L::warning, L::warning, C::hysteresis},
        {"free warning clears", G, 51200, 55091, 0, 0, L::warning, L::none, C::none},

        // Growth counts only near a limit.
        {"growth near the RSS limit", G, 315596, kFree, 6144, 0, L::none, L::elevated, C::growth},
        {"AD5X, 3D viewer loading", AD5X, 49152, 358 * 1024, 13 * 1024, 0, L::none, L::none,
         C::none},
        {"AD5M climbing under load", 112640, 25600, 51200, 3891, 0, L::none, L::elevated,
         C::growth},
        // Caches warming at print start add 1-4MB on a constrained board whose steady RSS
        // already arms the check.
        {"AD5M warm-up, 1.5MB", AD5M, 20480, 40960, 1536, 0, L::none, L::none, C::none},
        {"AD5M warm-up, 2.5MB", AD5M, 20480, 40960, 2560, 0, L::none, L::none, C::none},
        {"K1 warm-up, 1.5MB", K1, 35840, 126976, 1536, 0, L::none, L::none, C::none},
        // 5% of RAM in five minutes spends an AD5M's free memory within half an hour.
        {"AD5M leak", AD5M, 20480, 40960, AD5M * 5 / 100, 0, L::none, L::elevated, C::growth},
        {"K1 leak", K1, 35840, 126976, K1 * 5 / 100, 0, L::none, L::elevated, C::growth},

        // A warning that never clears escalates, so responders gated at critical can run.
        {"fresh dip", kTight, 12288, 11560, 0, 0, L::none, L::warning, C::available_warning},
        {"a second short of sustained", kTight, 12288, 11560, 0, 59, L::warning, L::warning,
         C::available_warning},
        {"sustained low free memory", kTight, 12288, 11560, 0, 60, L::warning, L::critical,
         C::sustained_low_available},
        {"sustained, healthy", G, 10240, kFree, 0, 600, L::none, L::none, C::none},
        {"415MB Pi mid-print", kPi, 130428, 168960, 0, 0, L::none, L::none, C::none},
        {"RSS warning with ample free never escalates", kPi, 171008, 168960, 0, 6000, L::warning,
         L::warning, C::rss_warning},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        MemoryInfo sys;
        sys.total_kb = r.total_kb;
        sys.available_kb = r.available_kb;
        MemoryStats stats;
        stats.vm_rss_kb = r.rss_kb;
        const auto a = assess_memory_pressure(stats, MemoryThresholds::for_device(sys), r.before,
                                              sys, r.growth_kb, r.sustained_secs);
        CHECK(a.level == r.level);
        CHECK(a.cause == r.cause);
    }
}

// The constrained band spans 2x in RAM (AD5M ~110MB to K1 ~209MB). On a K1 the app's steady state
// is 27-30MB, so a flat 30MB trigger would latch: tripped at steady state, cleared only below it.
TEST_CASE("MemoryThresholds: a 209MB K1 does not warn at its own steady-state RSS",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 209 * 1024;     // Creality K1 as reported by the firmware
    sys.available_kb = 130 * 1024; // healthy: the box is not short of memory
    REQUIRE(sys.is_constrained_device());

    auto t = MemoryThresholds::for_device(sys);

    // Steady state sits below the CLEAR threshold, or the level latches on the hold.
    REQUIRE(t.clear_warn_rss_kb > 30u * 1024);

    MemoryStats stats;
    stats.vm_rss_kb = 30 * 1024; // top of the observed 27-30MB steady range

    // Cold: no warning.
    REQUIRE(assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level ==
            MemoryPressureLevel::none);

    // Nor does it hold one.
    REQUIRE(assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0).level ==
            MemoryPressureLevel::none);

    // The growth gate is shut too.
    REQUIRE(stats.vm_rss_kb < t.warn_rss_kb / 2);
    const int64_t drift = static_cast<int64_t>(t.growth_5min_kb) + 512;
    REQUIRE(assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, drift).level ==
            MemoryPressureLevel::none);
}

// Telemetry sends these words.
TEST_CASE("memory pressure levels and causes have their own names", "[memory_monitor]") {
    using L = MemoryPressureLevel;
    using C = MemoryPressureCause;
    const std::pair<const char*, const char*> rows[] = {
        {pressure_level_to_string(L::none), "none"},
        {pressure_level_to_string(L::elevated), "elevated"},
        {pressure_level_to_string(L::warning), "warning"},
        {pressure_level_to_string(L::critical), "critical"},
        {memory_pressure_cause_code(C::none), "none"},
        {memory_pressure_cause_code(C::rss_warning), "rss_warning"},
        {memory_pressure_cause_code(C::sustained_low_available), "sustained_low_available"},
        {memory_pressure_cause_code(C::growth), "growth"},
    };
    for (const auto& [got, want] : rows) {
        CHECK(std::string(got) == want);
    }
}

TEST_CASE("should_report_memory_pressure: rises and real growth report, once each",
          "[memory_monitor]") {
    using L = MemoryPressureLevel;
    constexpr size_t kStep = 3 * 1024;
    struct Reading {
        L level;
        size_t rss_kb;
        bool interval_passed, report;
    };
    const Reading run[] = {
        // The interval floor defers a report without consuming it.
        {L::elevated, 100000, false, false},
        {L::elevated, 100000, true, true},
        {L::elevated, 100000, true, false},
        {L::elevated, 100000 + kStep - 1, true, false},
        {L::elevated, 100000 + kStep, true, true},
        {L::elevated, 100000 + kStep, true, false},
        {L::warning, 100000 + kStep, true, true},
        // A drop is silent and re-arms the higher level.
        {L::none, 90000, true, false},
        {L::elevated, 90000, true, true},
    };
    MemoryReportState state;
    int step = 0;
    for (const auto& r : run) {
        INFO("reading " << step++);
        CHECK(should_report_memory_pressure(state, r.level, r.rss_kb, kStep, r.interval_passed) ==
              r.report);
    }
}

#ifdef __linux__
TEST_CASE_METHOD(LVGLTestFixture, "a pressure responder is called until it is removed",
                 "[memory_monitor]") {
    auto& monitor = MemoryMonitor::instance();
    int calls = 0;
    const auto id = monitor.add_pressure_responder([&](MemoryPressureLevel) { ++calls; });
    const auto other = monitor.add_pressure_responder([](MemoryPressureLevel) {});
    REQUIRE(id != 0);
    CHECK(other != id);
    const auto warn = [&] {
        MemoryMonitorTestAccess::fire_warning(monitor, MemoryPressureLevel::warning, "test",
                                              MemoryStats{}, MemoryInfo{}, 0);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };

    warn();
    CHECK(calls == 1);
    monitor.remove_pressure_responder(id);
    monitor.remove_pressure_responder(id); // a no-op the second time
    warn();
    CHECK(calls == 1);
    monitor.remove_pressure_responder(other);
}
#endif

#ifdef __linux__
TEST_CASE_METHOD(LVGLTestFixture, "a reported memory warning carries its cause's reason code",
                 "[memory_monitor]") {
    auto& monitor = MemoryMonitor::instance();
    const auto previous = MemoryMonitorTestAccess::warning_callback(monitor);
    std::string code;
    monitor.set_warning_callback(
        [&code](const MemoryWarningEvent& event) { code = event.reason_code; });
    MemoryMonitorTestAccess::fire_warning(monitor, MemoryPressureLevel::warning, "test pressure",
                                          MemoryStats{}, MemoryInfo{}, 0, "available_warning");
    // The warning also queues its pressure response; it runs before the callback is restored.
    helix::ui::UpdateQueue::instance().drain();
    monitor.set_warning_callback(previous);
    CHECK(code == "available_warning");
}
#endif

#ifdef __linux__
TEST_CASE("MemoryMonitor sleeps between samples and still stops at once", "[memory_monitor]") {
    auto& monitor = MemoryMonitor::instance();
    monitor.stop();
    const auto fresh = helix::test::threads_started_by([&] { monitor.start(5000); });
    REQUIRE(fresh.size() == 1);

    const long start = helix::test::thread_voluntary_switches(fresh[0]);
    REQUIRE(start >= 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    CHECK(helix::test::thread_voluntary_switches(fresh[0]) - start <= 2);

    const auto t0 = std::chrono::steady_clock::now();
    monitor.stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1));
}
#endif

// Both spellings of each sanitizer guard are required: __SANITIZE_ADDRESS__ and
// __SANITIZE_THREAD__ are GCC's, clang answers only __has_feature, and the
// sanitizer jobs build with clang. Under either sanitizer the allocator is
// replaced and reports no free arena, so this test's setup cannot hold.
#if defined(__linux__) && defined(__GLIBC__) && !defined(__UCLIBC__) &&                            \
    !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__) &&                             \
    !(defined(__has_feature) && __has_feature(address_sanitizer)) &&                               \
    !(defined(__has_feature) && __has_feature(thread_sanitizer))
TEST_CASE("MemoryMonitor's first deep sample trims a stranded heap",
          "[memory_monitor][heap-trim][2215][slow]") {
    // The real allocator is the input and the periodic trim's own log line is
    // the output. The block is allocated whole before every other chunk is
    // freed: a chunk freed while it is the newest one merges back into the top
    // of the heap at once, and nothing is stranded. With the halves held, the
    // freed 64 kB chunks wait in the bins until a trim.
    constexpr size_t kChunkBytes = 64 * 1024;
    constexpr size_t kChunks = 128u * 1024 * 1024 / kChunkBytes;
    std::vector<void*> chunks;
    chunks.reserve(kChunks);
    for (size_t i = 0; i < kChunks; i++) {
        void* chunk = std::malloc(kChunkBytes);
        if (!chunk) {
            break;
        }
        std::memset(chunk, 1, kChunkBytes);
        chunks.push_back(chunk);
    }
    const bool allocated = chunks.size() == kChunks;
    for (size_t i = 0; i < chunks.size(); i += 2) {
        std::free(chunks[i]);
        chunks[i] = nullptr;
    }
    const size_t free_after_strand = allocator_free_bytes().value_or(0);

    LogCapture log(4096);
    // The monitor's own trace line, one per tick, is its progress. No public
    // API exposes a tick or drives a sample, so the test waits on these; the
    // clock only bounds a monitor that never ticks.
    auto ticks = [&log]() { return log.count_containing("[MemoryMonitor] RSS="); };
    auto& monitor = MemoryMonitor::instance();
    monitor.stop();
    // A deep sample runs on every sixth tick, and its trim line is written
    // before the next tick's trace line: seven tick lines mean one has run.
    monitor.start(50);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (ticks() < 7 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const bool ticked = ticks() >= 7;
    const int trims = log.count_containing("[Memory] Heap trim (periodic):");

    monitor.stop();
    for (void* chunk : chunks) {
        std::free(chunk);
    }

    REQUIRE(allocated);
    REQUIRE(free_after_strand >= kHeapTrimFreeThresholdBytes);
    REQUIRE(ticked);
    CHECK(trims == 1);
}
#endif

// should_release_heap_on_pressure()

TEST_CASE("should_release_heap_on_pressure: each rise releases once, a held level never",
          "[memory_monitor][heap-trim]") {
    using L = MemoryPressureLevel;
    constexpr int64_t kMin = 60 * 1000;
    HeapReleaseState state;

    SECTION("below warning never releases") {
        CHECK_FALSE(should_release_heap_on_pressure(state, L::none, 0));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::elevated, 5 * kMin));
    }

    SECTION("warning, held, then critical, held") {
        CHECK(should_release_heap_on_pressure(state, L::warning, 0));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::warning, 5 * kMin));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::warning, 10 * kMin));
        CHECK(should_release_heap_on_pressure(state, L::critical, 10 * kMin + 5000));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::critical, 15 * kMin + 5000));
        // Critical eases to warning: no new rise.
        CHECK_FALSE(should_release_heap_on_pressure(state, L::warning, 16 * kMin));
    }

    SECTION("straight to critical releases once, and warning after it does not") {
        CHECK(should_release_heap_on_pressure(state, L::critical, 0));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::warning, 1 * kMin));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::critical, 5 * kMin));
    }

    SECTION("a dispatch below warning ends the episode") {
        CHECK(should_release_heap_on_pressure(state, L::warning, 0));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::elevated, 1 * kMin));
        CHECK(should_release_heap_on_pressure(state, L::warning, 2 * kMin));
    }

    SECTION("a gap longer than the re-arm window ends the episode") {
        CHECK(should_release_heap_on_pressure(state, L::critical, 0));
        CHECK_FALSE(should_release_heap_on_pressure(state, L::critical, kHeapReleaseRearmMs));
        CHECK(should_release_heap_on_pressure(state, L::warning, 2 * kHeapReleaseRearmMs + 1));
    }
}

TEST_CASE("keeps_closed_ui_trees: only a good-tier board with memory to spare",
          "[memory_monitor]") {
    MemoryInfo info;
    info.available_kb = 300 * 1024;

    info.total_kb = 128 * 1024; // CC1, AD5M
    CHECK_FALSE(info.keeps_closed_ui_trees());
    info.total_kb = 400 * 1024; // normal tier
    CHECK_FALSE(info.keeps_closed_ui_trees());
    info.total_kb = 470 * 1024; // 512 MB class
    CHECK(info.keeps_closed_ui_trees());

    info.available_kb = 40 * 1024; // the same board while memory is low
    CHECK_FALSE(info.keeps_closed_ui_trees());

    info.total_kb = 0; // unreadable
    info.available_kb = 0;
    CHECK_FALSE(info.keeps_closed_ui_trees());
}
