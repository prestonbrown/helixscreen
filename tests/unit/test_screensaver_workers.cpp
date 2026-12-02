// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/saver_workers_test_access.h"
#include "../test_helpers/thread_probes.h"
#include "screensaver_workers.h"

#include <atomic>
#include <set>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::SaverWorkersFailingThreads;
using helix::ui::SaverWorkers;

TEST_CASE("saver workers run every lane once per job and return after the last",
          "[screensaver][saver_workers]") {
    SaverWorkers workers(3);
    REQUIRE(workers.lanes() == 3);
    const std::thread::id caller = std::this_thread::get_id();
    for (int job = 0; job < 50; job++) {
        std::vector<int> ran(3, 0);
        std::vector<std::thread::id> on(3);
        workers.run(3, [&](size_t lane) {
            ran[lane]++;
            on[lane] = std::this_thread::get_id();
        });
        // Nothing a lane wrote is still being written once run() returns.
        CHECK(ran == std::vector<int>{1, 1, 1});
        CHECK(on[0] == caller);
        CHECK(on[1] != caller);
        CHECK(on[2] != caller);
        CHECK(on[1] != on[2]);
    }
}

TEST_CASE("saver workers run fewer lanes when asked, and never more than they have",
          "[screensaver][saver_workers]") {
    SaverWorkers workers(3);
    std::atomic<int> calls{0};
    std::vector<int> ran(4, 0);
    const auto job = [&](size_t lane) {
        calls++;
        ran[lane]++;
    };
    workers.run(2, job);
    CHECK(ran == std::vector<int>{1, 1, 0, 0});
    workers.run(1, job);
    CHECK(ran == std::vector<int>{2, 1, 0, 0});
    workers.run(4, job);
    CHECK(ran == std::vector<int>{3, 2, 1, 0});
    CHECK(calls == 6);
}

TEST_CASE("saver workers run on the lanes that started when the system refuses a thread",
          "[screensaver][saver_workers]") {
    const size_t first_failing = GENERATE(size_t{1}, size_t{2});
    CAPTURE(first_failing);
    SaverWorkersFailingThreads failing(first_failing);
    SaverWorkers workers(3);
    CHECK(workers.lanes() == first_failing);
    std::vector<int> ran(3, 0);
    workers.run(3, [&](size_t lane) { ran[lane]++; });
    CHECK(ran == std::vector<int>{1, first_failing > 1 ? 1 : 0, 0});
}

TEST_CASE("one saver lane is the caller alone", "[screensaver][saver_workers]") {
    SaverWorkers workers(1);
    CHECK(workers.lanes() == 1);
    std::thread::id on;
    workers.run(3, [&](size_t) { on = std::this_thread::get_id(); });
    CHECK(on == std::this_thread::get_id());
}

#if defined(__linux__)
using helix::test::calling_thread_cpus;

TEST_CASE("saver workers given cores keep their lanes to them and leave the caller alone",
          "[screensaver][saver_workers]") {
    const std::set<int> before = calling_thread_cpus();
    REQUIRE_FALSE(before.empty());
    const int fast = *before.rbegin();
    {
        SaverWorkers workers(3, {fast});
        CHECK(calling_thread_cpus() == before);
        std::vector<std::set<int>> on(3);
        workers.run(3, [&](size_t lane) { on[lane] = calling_thread_cpus(); });
        CHECK(on[0] == before);
        CHECK(on[1] == std::set<int>{fast});
        CHECK(on[2] == std::set<int>{fast});
    }
    CHECK(calling_thread_cpus() == before);
}
#endif

#endif // HELIX_ENABLE_SCREENSAVER
