// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/pending_startup_warnings.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("PendingStartupWarnings: concurrent enqueue is safe", "[startup_warnings]") {
    auto& q = PendingStartupWarnings::instance();
    q.clear();

    // Under the 64-entry cap, so this is about threads and not overflow.
    constexpr int kThreads = 7;
    constexpr int kPerThread = 8;

    std::vector<std::thread> workers;
    for (int t = 0; t < kThreads; t++) {
        workers.emplace_back([&q, t]() {
            for (int i = 0; i < kPerThread; i++) {
                q.enqueue(PendingStartupWarnings::Severity::WARNING,
                          "t" + std::to_string(t) + "_" + std::to_string(i));
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }

    int count = 0;
    q.drain([&](auto, auto&, auto) { count++; });
    REQUIRE(count == kThreads * kPerThread);
}
