// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/saver_workers_test_access.h"
#include "../test_helpers/thread_probes.h"
#include "screensaver_workers.h"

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

TEST_CASE("saver workers run as many lanes as asked, and never more than they have",
          "[screensaver][saver_workers]") {
    struct Row {
        const char* name;
        size_t have;
        size_t asked;
        std::vector<int> ran;
    };
    const Row rows[] = {
        {"two of three", 3, 2, {1, 1, 0}},
        {"one of three", 3, 1, {1, 0, 0}},
        {"four of three", 3, 4, {1, 1, 1}},
        {"three of one", 1, 3, {1, 0, 0}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        SaverWorkers workers(row.have);
        CHECK(workers.lanes() == row.have);
        std::vector<int> ran(3, 0);
        std::thread::id first_on;
        workers.run(row.asked, [&](size_t lane) {
            ran[lane]++;
            if (lane == 0) {
                first_on = std::this_thread::get_id();
            }
        });
        CHECK(ran == row.ran);
        CHECK(first_on == std::this_thread::get_id());
    }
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
