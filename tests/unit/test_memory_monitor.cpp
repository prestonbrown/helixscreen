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

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// =============================================================================
// MemoryThresholds::for_device()
// =============================================================================

TEST_CASE("MemoryThresholds for constrained device", "[memory_monitor]") {
    MemoryInfo info;
    info.total_kb = 110 * 1024; // 110MB — AD5M
    info.available_kb = 60 * 1024;

    auto t = MemoryThresholds::for_device(info);

    // Constrained tier scales like every other tier, with 30MB/40MB floors:
    //   warn = max(30MB, total * 30%), critical = max(40MB, total * 50%)
    // At 110MB the scaled values win (33MB / 55MB).
    REQUIRE(t.warn_rss_kb == info.total_kb * 30 / 100);
    REQUIRE(t.critical_rss_kb == info.total_kb * 50 / 100);
    REQUIRE(t.warn_rss_kb == 33u * 1024);
    REQUIRE(t.critical_rss_kb == 55u * 1024);
    REQUIRE(t.warn_available_kb == 15 * 1024);
    REQUIRE(t.critical_available_kb == 8 * 1024);
    // Growth is a share of RAM too, over the 1MB floor: 110MB * 3% = 3379KB.
    REQUIRE(t.growth_5min_kb == 3379);
    // A constrained board's free arena never reaches the large-host trim threshold.
    REQUIRE(t.heap_trim_free_bytes == kHeapTrimFreeThresholdConstrainedBytes);
    REQUIRE(t.heap_trim_free_bytes < kHeapTrimFreeThresholdBytes);

    // Hysteresis: clear at 90% for RSS, 110% for available
    REQUIRE(t.clear_warn_rss_kb == t.warn_rss_kb * 90 / 100);
    REQUIRE(t.clear_critical_rss_kb == t.critical_rss_kb * 90 / 100);
    REQUIRE(t.clear_warn_available_kb == t.warn_available_kb * 110 / 100);
    REQUIRE(t.clear_critical_available_kb == t.critical_available_kb * 110 / 100);
}

TEST_CASE("MemoryThresholds for normal device", "[memory_monitor]") {
    MemoryInfo info;
    info.total_kb = 400 * 1024; // 400MB
    info.available_kb = 200 * 1024;

    auto t = MemoryThresholds::for_device(info);

    // Normal tier: warn = max(120MB, 40%), critical = max(180MB, 50%).
    // At 400MB, 40% = 160MB and 50% = 200MB both beat their floors.
    REQUIRE(t.warn_rss_kb == 160u * 1024);
    REQUIRE(t.critical_rss_kb == info.total_kb * 50 / 100);
    REQUIRE(t.critical_rss_kb == 200u * 1024);
    REQUIRE(t.growth_5min_kb == 3u * 1024);
    REQUIRE(t.heap_trim_free_bytes == kHeapTrimFreeThresholdBytes);
}

TEST_CASE("MemoryThresholds for good device", "[memory_monitor]") {
    MemoryInfo info;
    info.total_kb = 2048 * 1024; // 2GB
    info.available_kb = 1500 * 1024;

    auto t = MemoryThresholds::for_device(info);

    // "good" tier scales RSS as a fraction of total RAM, with 180MB/230MB floors:
    //   warn     = max(180MB, total * 30%)
    //   critical = max(230MB, total * 50%)
    // At 2GB total, the scaled values win.
    REQUIRE(t.warn_rss_kb == info.total_kb * 30 / 100);
    REQUIRE(t.critical_rss_kb == info.total_kb * 50 / 100);
    REQUIRE(t.growth_5min_kb == 5u * 1024);
    REQUIRE(t.heap_trim_free_bytes == kHeapTrimFreeThresholdBytes);
}

TEST_CASE("MemoryThresholds for good device honors RSS floor on small good devices",
          "[memory_monitor]") {
    // 512MB device: 30% = 153MB < 180MB floor; 50% = 256MB > 230MB floor.
    MemoryInfo info;
    info.total_kb = 512 * 1024;
    info.available_kb = 400 * 1024;

    auto t = MemoryThresholds::for_device(info);

    REQUIRE(t.warn_rss_kb == 180u * 1024);
    REQUIRE(t.critical_rss_kb == info.total_kb * 50 / 100);
}

TEST_CASE("MemoryThresholds: 512MB-class AD5X classifies as good, not normal", "[memory_monitor]") {
    // AD5X is physically 512MB but reports ~473MB usable after firmware reserves
    // kernel/CMA/framebuffer. It must land in the "good" tier (growth 5MB/5min,
    // RSS floors) rather than "normal" (growth 3MB/5min) so a 512MB board is not
    // bucketed with 256-448MB devices.
    MemoryInfo info;
    info.total_kb = 473 * 1024;
    info.available_kb = 380 * 1024;

    REQUIRE(info.is_good_device());
    REQUIRE_FALSE(info.is_normal_device());
    REQUIRE_FALSE(info.is_constrained_device());

    auto t = MemoryThresholds::for_device(info);
    REQUIRE(t.warn_rss_kb == 180u * 1024); // good-tier floor, not the 120MB normal value
    REQUIRE(t.growth_5min_kb == 5u * 1024);
}

// =============================================================================
// assess_memory_pressure(): the level it lands on
// =============================================================================

TEST_CASE("assess_memory_pressure level: no pressure when under thresholds", "[memory_monitor]") {
    MemoryStats stats;
    stats.vm_rss_kb = 10 * 1024; // 10MB — well under any threshold

    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;

    auto t = MemoryThresholds::for_device(sys);

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::none);
}

TEST_CASE("assess_memory_pressure level: warning when RSS exceeds warn threshold",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = t.warn_rss_kb + 1024; // Above warn

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::warning);
}

TEST_CASE("assess_memory_pressure level: critical when RSS exceeds critical threshold",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = t.critical_rss_kb + 1024;

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::critical);
}

TEST_CASE("assess_memory_pressure level: elevated from growth when near RSS limit",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    // Already past half the warn threshold — fast growth here IS a signal.
    stats.vm_rss_kb = t.warn_rss_kb / 2 + 1024;

    int64_t growth = static_cast<int64_t>(t.growth_5min_kb) + 1024;

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, growth).level;
    REQUIRE(level == MemoryPressureLevel::elevated);
}

TEST_CASE("assess_memory_pressure level: growth ignored when device is healthy",
          "[memory_monitor]") {
    // The AD5X print-start regression: 512MB-class device, RSS ~48MB, ~360MB
    // free, +13MB/5min from the 3D viewer load. RSS is far below warn_rss/2 and
    // available is far above 2x warn_available, so growth must NOT escalate.
    MemoryInfo sys;
    sys.total_kb = 473 * 1024; // AD5X reports ~473MB usable of 512MB physical
    sys.available_kb = 358 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = 48 * 1024; // Healthy: ~10% of total, well under warn_rss/2

    int64_t growth = 13 * 1024; // +13MB over 5min — exceeds the threshold

    REQUIRE(growth > static_cast<int64_t>(t.growth_5min_kb));
    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, growth).level;
    REQUIRE(level == MemoryPressureLevel::none);
}

TEST_CASE("assess_memory_pressure level: growth still warns constrained device under load",
          "[memory_monitor]") {
    // AD5M 128MB: RSS climbing during a print sits above warn_rss/2 (15MB), so
    // rapid growth correctly escalates — this is where it actually matters.
    MemoryInfo sys;
    sys.total_kb = 110 * 1024; // AD5M ~110MB usable
    sys.available_kb = 50 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = 25 * 1024; // Above warn_rss/2 (16.5MB) but under warn_rss (33MB)

    int64_t growth = static_cast<int64_t>(t.growth_5min_kb) + 512;

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, growth).level;
    REQUIRE(level == MemoryPressureLevel::elevated);
}

namespace {
// A constrained board mid-print: RSS at its steady state, which sits above
// warn_rss/2 on both boards, so the growth check is armed by RSS alone.
struct ConstrainedBoard {
    const char* name;
    size_t total_kb;
    size_t rss_kb;
    size_t available_kb;
};
const ConstrainedBoard kConstrainedBoards[] = {
    {"AD5M", 114 * 1024, 20 * 1024, 40 * 1024},
    {"K1", 209 * 1024, 35 * 1024, 124 * 1024},
};

MemoryInfo board_info(const ConstrainedBoard& board) {
    MemoryInfo sys;
    sys.total_kb = board.total_kb;
    sys.available_kb = board.available_kb;
    return sys;
}
} // namespace

TEST_CASE("assess_memory_pressure level: a constrained board's print-start warm-up stays quiet",
          "[memory_monitor][2215]") {
    // Caches warming at print start add 1-4MB inside one window on these boards,
    // and their steady-state RSS keeps near_rss_limit true, so the growth budget
    // alone decides. Two weeks of field telemetry put the constrained-tier growth
    // events at a 1.3MB median and a 2.7MB 90th percentile, every one on a board
    // whose RSS oscillates in a fixed band for days: a warm-up, not a leak.
    struct Case {
        const char* name;
        ConstrainedBoard board;
        int64_t growth_kb;
    };
    const Case cases[] = {
        {"AD5M, +1.5MB", kConstrainedBoards[0], 1536},
        {"AD5M, +2.5MB", kConstrainedBoards[0], 2560},
        {"K1, +1.5MB", kConstrainedBoards[1], 1536},
    };

    for (const Case& c : cases) {
        INFO(c.name);
        const MemoryInfo sys = board_info(c.board);
        REQUIRE(sys.is_constrained_device());
        const auto t = MemoryThresholds::for_device(sys);

        MemoryStats stats;
        stats.vm_rss_kb = c.board.rss_kb;
        // The setup reaches the branch: RSS alone arms the growth check, no
        // other band is breached, and the growth is over the old flat 1MB line.
        REQUIRE(stats.vm_rss_kb >= t.warn_rss_kb / 2);
        REQUIRE(stats.vm_rss_kb < t.warn_rss_kb);
        REQUIRE(sys.available_kb > t.warn_available_kb * 2);
        REQUIRE(c.growth_kb > 1024);

        const auto a =
            assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, c.growth_kb, 0);
        CHECK(a.level == MemoryPressureLevel::none);
        CHECK(a.cause == MemoryPressureCause::none);
    }
}

TEST_CASE(
    "assess_memory_pressure level: growth that is a real share of a constrained board's RAM still "
    "escalates",
    "[memory_monitor][2215]") {
    // 5% of RAM in five minutes is 68MB/h on an AD5M: it spends the board's
    // free memory inside half an hour, so it is a leak on any board.
    for (const ConstrainedBoard& board : kConstrainedBoards) {
        INFO(board.name);
        const MemoryInfo sys = board_info(board);
        const auto t = MemoryThresholds::for_device(sys);

        MemoryStats stats;
        stats.vm_rss_kb = board.rss_kb;
        REQUIRE(stats.vm_rss_kb >= t.warn_rss_kb / 2);
        REQUIRE(stats.vm_rss_kb < t.warn_rss_kb);
        REQUIRE(sys.available_kb > t.warn_available_kb * 2);

        const int64_t growth = static_cast<int64_t>(board.total_kb) * 5 / 100;
        const auto a = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, growth, 0);
        CHECK(a.level == MemoryPressureLevel::elevated);
        CHECK(a.cause == MemoryPressureCause::growth);
    }
}

TEST_CASE("MemoryThresholds: a 209MB K1 does not warn at its own steady-state RSS",
          "[memory_monitor]") {
    // The constrained band spans 2x in RAM (AD5M ~110MB to K1/K1C ~209-214MB),
    // and its flat 30MB warn threshold was chosen for the small end. On the K1
    // the app's steady state is 27-30MB, so the trigger sat AT steady state and
    // the 90% clear threshold (27MB) sat BELOW it: once tripped, the warning
    // could never clear. Field evidence (bundle 5J49T5RU, 66 minutes): a memory
    // warning every 5 minutes with 130MB free, 10 pressure dispatches, every
    // one completing +0kB, one of them destroying the print-status overlay tree.
    MemoryInfo sys;
    sys.total_kb = 209 * 1024;     // Creality K1 as reported by the firmware
    sys.available_kb = 130 * 1024; // healthy: the box is not short of memory
    REQUIRE(sys.is_constrained_device());

    auto t = MemoryThresholds::for_device(sys);

    // Steady state must sit below the CLEAR threshold, not merely below the
    // trigger - otherwise the level latches on the hysteresis hold arm.
    REQUIRE(t.clear_warn_rss_kb > 30u * 1024);

    MemoryStats stats;
    stats.vm_rss_kb = 30 * 1024; // top of the observed 27-30MB steady range

    // Cold: no warning.
    REQUIRE(assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level ==
            MemoryPressureLevel::none);

    // And critically, it does not HOLD one either. Passing warning as the
    // current level is what the latch looked like in the field: every 5-minute
    // sample re-entered with warning and the hold arm handed it straight back.
    REQUIRE(assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0).level ==
            MemoryPressureLevel::none);

    // The growth gate must be shut too. near_rss_limit = RSS >= warn_rss/2 was
    // permanently true at 15MB, so any 1MB drift escalated to elevated.
    REQUIRE(stats.vm_rss_kb < t.warn_rss_kb / 2);
    const int64_t drift = static_cast<int64_t>(t.growth_5min_kb) + 512;
    REQUIRE(assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, drift).level ==
            MemoryPressureLevel::none);
}

TEST_CASE("MemoryThresholds: scaling never lowers a threshold below its band floor",
          "[memory_monitor]") {
    // The scaling is std::max against the old flat value, so no device that was
    // quiet before can start warning. Check the small end of each band, where
    // the floor is what wins.
    struct Case {
        size_t total_mb;
        size_t min_warn_mb;
        size_t min_crit_mb;
    };
    // 64MB and 200MB are constrained; 256MB normal; 448MB and 512MB good.
    const Case cases[] = {
        {64, 30, 40}, {200, 30, 40}, {256, 120, 180}, {448, 180, 230}, {512, 180, 230}};

    for (const auto& c : cases) {
        MemoryInfo info;
        info.total_kb = c.total_mb * 1024;
        info.available_kb = info.total_kb / 2;
        auto t = MemoryThresholds::for_device(info);
        INFO("total_mb=" << c.total_mb);
        REQUIRE(t.warn_rss_kb >= c.min_warn_mb * 1024);
        REQUIRE(t.critical_rss_kb >= c.min_crit_mb * 1024);
        REQUIRE(t.critical_rss_kb > t.warn_rss_kb);
        REQUIRE(t.clear_warn_rss_kb < t.warn_rss_kb);
    }
}

TEST_CASE("assess_memory_pressure level: available memory triggers warning", "[memory_monitor]") {
    MemoryInfo sys_init;
    sys_init.total_kb = 2048 * 1024;
    sys_init.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys_init);

    // Set available between critical and warn thresholds
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = (t.warn_available_kb + t.critical_available_kb) / 2;

    MemoryStats stats;
    stats.vm_rss_kb = 50 * 1024; // Under RSS threshold

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::warning);
}

TEST_CASE("assess_memory_pressure level: available memory triggers critical", "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 10 * 1024; // Below critical_available_kb (24MB for good tier)
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = 50 * 1024;

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::critical);
}

// =============================================================================
// Hysteresis tests
// =============================================================================

TEST_CASE("assess_memory_pressure level: RSS hysteresis holds a level until it falls below clear",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys);
    REQUIRE(t.clear_critical_rss_kb - 1024 > t.clear_warn_rss_kb);
    struct Step {
        size_t rss_kb;
        MemoryPressureLevel current;
        MemoryPressureLevel expected;
    };
    const Step steps[] = {
        // Between clear and trigger: the level holds.
        {(t.clear_warn_rss_kb + t.warn_rss_kb) / 2, MemoryPressureLevel::warning,
         MemoryPressureLevel::warning},
        {(t.clear_critical_rss_kb + t.critical_rss_kb) / 2, MemoryPressureLevel::critical,
         MemoryPressureLevel::critical},
        // Below clear: warning clears; critical clears to the warning it still holds.
        {t.clear_warn_rss_kb - 1024, MemoryPressureLevel::warning, MemoryPressureLevel::none},
        {t.clear_critical_rss_kb - 1024, MemoryPressureLevel::critical,
         MemoryPressureLevel::warning},
    };
    for (const Step& step : steps) {
        CAPTURE(step.rss_kb);
        MemoryStats stats;
        stats.vm_rss_kb = step.rss_kb;
        CHECK(assess_memory_pressure(stats, t, step.current, sys, 0).level == step.expected);
    }
}

TEST_CASE("assess_memory_pressure level: available memory hysteresis", "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = 50 * 1024; // Under RSS thresholds

    SECTION("holds warning when available between trigger and clear") {
        // Available above trigger (so wouldn't freshly trigger) but below clear
        sys.available_kb = (t.warn_available_kb + t.clear_warn_available_kb) / 2;

        auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0).level;
        REQUIRE(level == MemoryPressureLevel::warning);
    }

    SECTION("clears warning when available rises above clear threshold") {
        sys.available_kb = t.clear_warn_available_kb + 1024;

        auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0).level;
        REQUIRE(level == MemoryPressureLevel::none);
    }
}

// =============================================================================
// Zero-stats guard (non-Linux)
// =============================================================================

TEST_CASE("assess_memory_pressure level: zero stats produce no pressure", "[memory_monitor]") {
    MemoryStats stats; // All zeros
    MemoryInfo sys;
    sys.total_kb = 0;
    sys.available_kb = 0;
    auto t = MemoryThresholds::for_device(sys);

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::none);
}

// =============================================================================
// Pressure responder registry
// =============================================================================

TEST_CASE("MemoryMonitor pressure responder registration", "[memory_monitor]") {
    auto& monitor = MemoryMonitor::instance();

    SECTION("add and remove responder") {
        std::atomic<int> call_count{0};
        auto id =
            monitor.add_pressure_responder([&](MemoryPressureLevel) { call_count.fetch_add(1); });

        REQUIRE(id != 0);
        monitor.remove_pressure_responder(id);

        // Removing again is a no-op
        monitor.remove_pressure_responder(id);
    }

    SECTION("multiple responders get unique IDs") {
        auto id1 = monitor.add_pressure_responder([](MemoryPressureLevel) {});
        auto id2 = monitor.add_pressure_responder([](MemoryPressureLevel) {});

        REQUIRE(id1 != id2);

        monitor.remove_pressure_responder(id1);
        monitor.remove_pressure_responder(id2);
    }
}

// =============================================================================
// pressure_level_to_string
// =============================================================================

TEST_CASE("pressure_level_to_string", "[memory_monitor]") {
    REQUIRE(std::string(pressure_level_to_string(MemoryPressureLevel::none)) == "none");
    REQUIRE(std::string(pressure_level_to_string(MemoryPressureLevel::elevated)) == "elevated");
    REQUIRE(std::string(pressure_level_to_string(MemoryPressureLevel::warning)) == "warning");
    REQUIRE(std::string(pressure_level_to_string(MemoryPressureLevel::critical)) == "critical");
}

// =============================================================================
// Additional edge case tests
// =============================================================================

TEST_CASE("assess_memory_pressure level: critical drops directly to none", "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    // RSS drops below all clear thresholds in one step
    MemoryStats stats;
    stats.vm_rss_kb = t.clear_warn_rss_kb - 1024;

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::critical, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::none);
}

TEST_CASE("assess_memory_pressure level: RSS warning + available critical escalates to critical",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    // RSS triggers warning, available triggers critical — should escalate to critical
    MemoryStats stats;
    stats.vm_rss_kb = t.warn_rss_kb + 1024;
    sys.available_kb = t.critical_available_kb - 1024;

    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0).level;
    REQUIRE(level == MemoryPressureLevel::critical);
}

TEST_CASE("assess_memory_pressure level: a warning that never clears escalates to critical",
          "[memory_monitor]") {
    // A 117MB box whose steady state sits between the two available-memory
    // bands: permanently in warning, never critical, so every responder gated
    // at critical is unreachable.
    MemoryInfo sys;
    sys.total_kb = 117232;
    sys.available_kb = 11560;
    auto t = MemoryThresholds::for_device(sys);
    REQUIRE(sys.available_kb <= t.warn_available_kb);
    REQUIRE(sys.available_kb > t.critical_available_kb);

    MemoryStats stats;
    stats.vm_rss_kb = 12 * 1024; // below every RSS band

    SECTION("a fresh dip is only a warning") {
        auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0, 0).level;
        REQUIRE(level == MemoryPressureLevel::warning);
    }

    SECTION("still only a warning just before the escalation point") {
        auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0,
                                            t.sustained_warning_secs_to_critical - 1)
                         .level;
        REQUIRE(level == MemoryPressureLevel::warning);
    }

    SECTION("sustained at the floor becomes critical") {
        auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0,
                                            t.sustained_warning_secs_to_critical)
                         .level;
        REQUIRE(level == MemoryPressureLevel::critical);
    }
}

TEST_CASE("assess_memory_pressure level: sustained time cannot invent pressure that is not there",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 2048 * 1024;
    sys.available_kb = 1500 * 1024;
    auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = 10 * 1024;

    // No band is breached, so a large sustained count must stay at none rather
    // than escalating a device that is simply healthy.
    auto level = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0,
                                        t.sustained_warning_secs_to_critical * 10)
                     .level;
    REQUIRE(level == MemoryPressureLevel::none);
}

// =============================================================================
// assess_memory_pressure() / describe_memory_pressure()
// =============================================================================

namespace {
// A ~415MB Pi driving a printer mid-print: RSS 127MB flat, ~165MB free.
MemoryInfo pi_415mb() {
    MemoryInfo sys;
    sys.total_kb = 415 * 1024;
    sys.available_kb = 165 * 1024;
    return sys;
}
} // namespace

TEST_CASE("assess_memory_pressure: a 415MB Pi mid-print is not under pressure",
          "[memory_monitor]") {
    const MemoryInfo sys = pi_415mb();
    const auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = 130428;

    const auto a = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0, 0);
    REQUIRE(a.level == MemoryPressureLevel::none);
    REQUIRE(a.cause == MemoryPressureCause::none);
}

TEST_CASE("assess_memory_pressure: an RSS warning with ample free memory never escalates",
          "[memory_monitor]") {
    const MemoryInfo sys = pi_415mb();
    const auto t = MemoryThresholds::for_device(sys);
    REQUIRE(sys.available_kb > t.clear_warn_available_kb);

    MemoryStats stats;
    stats.vm_rss_kb = t.warn_rss_kb + 1024;

    const auto a = assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0,
                                          t.sustained_warning_secs_to_critical * 100);
    REQUIRE(a.level == MemoryPressureLevel::warning);
    REQUIRE(a.cause == MemoryPressureCause::rss_warning);
}

TEST_CASE("describe_memory_pressure: the reason names the band that set the level",
          "[memory_monitor]") {
    MemoryInfo sys;
    sys.total_kb = 117232;
    sys.available_kb = 11560; // between the available-memory bands
    const auto t = MemoryThresholds::for_device(sys);

    MemoryStats stats;
    stats.vm_rss_kb = t.warn_rss_kb + 1024; // RSS also in its warning band

    SECTION("held low free memory escalates and says so") {
        const auto a = assess_memory_pressure(stats, t, MemoryPressureLevel::warning, sys, 0,
                                              t.sustained_warning_secs_to_critical);
        REQUIRE(a.level == MemoryPressureLevel::critical);
        REQUIRE(a.cause == MemoryPressureCause::sustained_low_available);
        const auto reason = describe_memory_pressure(a, stats, t, sys, 0);
        REQUIRE(reason.find("System available") != std::string::npos);
        REQUIRE(reason.find("RSS") == std::string::npos);
    }

    SECTION("an RSS critical says critical") {
        stats.vm_rss_kb = t.critical_rss_kb + 1024;
        const auto a = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0, 0);
        REQUIRE(a.cause == MemoryPressureCause::rss_critical);
        REQUIRE(describe_memory_pressure(a, stats, t, sys, 0).find("critical threshold") !=
                std::string::npos);
    }

    SECTION("an RSS warning says warning") {
        sys.available_kb = 200 * 1024;
        const auto a = assess_memory_pressure(stats, t, MemoryPressureLevel::none, sys, 0, 0);
        REQUIRE(a.level == MemoryPressureLevel::warning);
        REQUIRE(describe_memory_pressure(a, stats, t, sys, 0).find("warning threshold") !=
                std::string::npos);
    }
}

TEST_CASE("memory_pressure_cause_code: every cause has its own measurement-free id",
          "[memory_monitor]") {
    CHECK(std::string(memory_pressure_cause_code(MemoryPressureCause::rss_warning)) ==
          "rss_warning");
    CHECK(std::string(memory_pressure_cause_code(MemoryPressureCause::sustained_low_available)) ==
          "sustained_low_available");
    CHECK(std::string(memory_pressure_cause_code(MemoryPressureCause::growth)) == "growth");
    CHECK(std::string(memory_pressure_cause_code(MemoryPressureCause::none)) == "none");
}

// =============================================================================
// should_report_memory_pressure()
// =============================================================================

TEST_CASE("should_report_memory_pressure: a held level reports once", "[memory_monitor]") {
    MemoryReportState state;
    constexpr size_t kStep = 3 * 1024;

    REQUIRE(
        should_report_memory_pressure(state, MemoryPressureLevel::warning, 130428, kStep, true));
    for (int i = 0; i < 100; ++i) {
        REQUIRE_FALSE(should_report_memory_pressure(state, MemoryPressureLevel::warning, 130428,
                                                    kStep, true));
    }
}

TEST_CASE("should_report_memory_pressure: rises and real growth report", "[memory_monitor]") {
    MemoryReportState state;
    constexpr size_t kStep = 3 * 1024;

    REQUIRE(
        should_report_memory_pressure(state, MemoryPressureLevel::elevated, 100000, kStep, true));
    SECTION("a rise to a higher level reports") {
        REQUIRE(should_report_memory_pressure(state, MemoryPressureLevel::warning, 100000, kStep,
                                              true));
    }
    SECTION("growth below the step stays quiet, at the step reports") {
        REQUIRE_FALSE(should_report_memory_pressure(state, MemoryPressureLevel::elevated,
                                                    100000 + kStep - 1, kStep, true));
        REQUIRE(should_report_memory_pressure(state, MemoryPressureLevel::elevated, 100000 + kStep,
                                              kStep, true));
        REQUIRE_FALSE(should_report_memory_pressure(state, MemoryPressureLevel::elevated,
                                                    100000 + kStep, kStep, true));
    }
    SECTION("a drop is silent and re-arms the higher level") {
        REQUIRE_FALSE(
            should_report_memory_pressure(state, MemoryPressureLevel::none, 90000, kStep, true));
        REQUIRE(should_report_memory_pressure(state, MemoryPressureLevel::elevated, 90000, kStep,
                                              true));
    }
}

TEST_CASE("should_report_memory_pressure: the interval floor defers without consuming",
          "[memory_monitor]") {
    MemoryReportState state;
    REQUIRE_FALSE(
        should_report_memory_pressure(state, MemoryPressureLevel::critical, 1000, 1024, false));
    REQUIRE(should_report_memory_pressure(state, MemoryPressureLevel::critical, 1000, 1024, true));
}

#ifdef __linux__
// =============================================================================
// Pressure-response completion ordering
// =============================================================================

TEST_CASE_METHOD(LVGLTestFixture,
                 "MemoryMonitor: pressure completion sample runs after async widget deletes",
                 "[memory_monitor][1675]") {
    // The completion log's RSS sample must land after the widget deletes the
    // responders deferred. The completion hops UpdateQueue twice while the
    // deletes are period-0 timers created in the first hop's drain, so the
    // sample runs in a later drain than the handler pass that freed the
    // widgets. The tracked object logs its delete event into the same ring
    // the completion line lands in: capture order is execution order.
    LogCapture log(512);

    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_t* tracked = lv_obj_create(parent);
    lv_obj_add_event_cb(
        tracked, [](lv_event_t*) { spdlog::info("[1675] tracked object deleted"); },
        LV_EVENT_DELETE, nullptr);

    auto& monitor = MemoryMonitor::instance();
    // A stub widget-tree responder: hop to the UI thread, then defer the delete
    // one async step, the way the print-status teardown responder does.
    auto id = monitor.add_pressure_responder([tracked](MemoryPressureLevel) {
        helix::ui::queue_update([tracked]() { lv_obj_delete_async(tracked); });
    });

    MemoryMonitorTestAccess::fire_warning(monitor, MemoryPressureLevel::warning, "test pressure",
                                          MemoryStats{}, MemoryInfo{}, 0);

    // Unregister before the assertions: a failed REQUIRE below would skip the
    // removal, leaving a responder in the process-wide singleton holding a
    // pointer to a widget this fixture is about to destroy.
    monitor.remove_pressure_responder(id);

    // The first tick iteration drains the queue — creating the delete timer
    // and queueing the completion's second hop — then fires the ready delete
    // timer; a later iteration within this same process_lvgl(50) call drains
    // the second hop and runs the sample.
    process_lvgl(50);

    const auto lines = log.lines();
    size_t deleted_at = lines.size();
    size_t complete_at = lines.size();
    for (size_t i = 0; i < lines.size(); i++) {
        if (deleted_at == lines.size() &&
            lines[i].find("tracked object deleted") != std::string::npos) {
            deleted_at = i;
        }
        if (complete_at == lines.size() &&
            lines[i].find("Pressure response complete") != std::string::npos) {
            complete_at = i;
        }
    }

    REQUIRE(deleted_at < lines.size());  // the deferred delete actually ran
    REQUIRE(complete_at < lines.size()); // ...and the completion sampled
    REQUIRE(deleted_at < complete_at);   // the sample lands after the delete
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
TEST_CASE(
    "MemoryMonitor's deep sample trims a stranded heap, holds the floor, and forgets a trim on "
    "restart",
    "[memory_monitor][heap-trim][2215]") {
    // The real allocator is the input and the periodic trim's own log line is
    // the output. The block is allocated whole before every other chunk is
    // freed: a chunk freed while it is the newest one merges back into the top
    // of the heap at once, and nothing is stranded. With the halves held, the
    // freed 64 kB chunks wait in the bins until a trim.
    constexpr size_t kChunkBytes = 64 * 1024;
    constexpr size_t kChunksPerBlock = 128u * 1024 * 1024 / kChunkBytes;
    std::vector<void*> chunks;
    chunks.reserve(2 * kChunksPerBlock);
    bool allocated = true;
    auto strand = [&]() {
        const size_t base = chunks.size();
        for (size_t i = 0; i < kChunksPerBlock && allocated; i++) {
            void* chunk = std::malloc(kChunkBytes);
            if (!chunk) {
                allocated = false;
                break;
            }
            std::memset(chunk, 1, kChunkBytes);
            chunks.push_back(chunk);
        }
        for (size_t i = base; i < chunks.size(); i += 2) {
            std::free(chunks[i]);
            chunks[i] = nullptr;
        }
    };

    LogCapture log(4096);
    // The monitor's own trace line, one per tick, is its progress. No public
    // API exposes a tick or drives a sample, so the test waits on these; the
    // clock only bounds a monitor that never ticks.
    auto ticks = [&log]() { return log.count_containing("[MemoryMonitor] RSS="); };
    auto wait_ticks = [&](int at_least) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (ticks() < at_least && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return ticks() >= at_least;
    };
    auto trims = [&log]() { return log.count_containing("[Memory] Heap trim (periodic):"); };

    auto& monitor = MemoryMonitor::instance();
    // The heap is stranded before the monitor runs: a run's first deep sample
    // reads the allocator whatever the RSS says, and it must find the heap
    // stranded already, not part way there.
    strand();
    // The freed halves wait in the allocator's bins, where the sample reads them.
    const size_t free_after_strand = allocator_free_bytes().value_or(0);
    monitor.stop();
    // 50 ms ticks put a deep sample every 300 ms.
    monitor.start(50);

    // A deep sample runs on every sixth tick, and its trim line is written
    // before the next tick's trace line: seven tick lines mean one has run.
    const bool ticked = wait_ticks(7);
    const int trims_first = trims();

    // 64 MB more free clears the level; inside the floor it must not trim.
    strand();
    const int ticks_before = ticks();
    const bool sampled = wait_ticks(ticks_before + 13);
    const int trims_after = trims();

    // A run that starts after a trim remembers none of it: with the heap
    // stranded again it trims at its first deep sample, not 30 s after the last.
    strand();
    const int ticks_mid = ticks();
    monitor.stop();
    monitor.start(50);
    const bool restarted = wait_ticks(ticks_mid + 7);
    const int trims_on_restart = trims();

    monitor.stop();
    for (void* chunk : chunks) {
        std::free(chunk);
    }

    REQUIRE(allocated);
    REQUIRE(free_after_strand >= kHeapTrimFreeThresholdBytes);
    INFO("monitor ticks seen: " << ticks() << ", periodic trim lines: " << trims_on_restart);
    REQUIRE(ticked);
    REQUIRE(trims_first == 1); // the deep sample trimmed
    REQUIRE(sampled);          // at least two deep samples ran inside the floor
    CHECK(trims_after == 1);
    REQUIRE(restarted);
    CHECK(trims_on_restart == 2); // the new run forgot the last trim's cooldown
}
#endif

// =============================================================================
// should_release_heap_on_pressure()
// =============================================================================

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
