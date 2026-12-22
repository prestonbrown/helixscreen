// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/pending_startup_warnings.h"
#include "../test_helpers/log_capture.h"

#include <atomic>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {
struct CapturedWarning {
    PendingStartupWarnings::Severity severity;
    std::string message;
    uint32_t duration_ms;
};
} // namespace

TEST_CASE("PendingStartupWarnings: drain hands each entry out once, in order",
          "[startup_warnings]") {
    using Severity = PendingStartupWarnings::Severity;
    auto& q = PendingStartupWarnings::instance();
    q.clear();

    q.enqueue(Severity::WARNING, "dup text");
    q.enqueue(Severity::WARNING, "dup text"); // two layers report one condition
    q.enqueue(Severity::ERROR, "dup text");
    q.enqueue(Severity::INFO, "third");
    q.enqueue(Severity::WARNING, "sticky", 0);

    std::vector<CapturedWarning> got;
    const auto take = [&](Severity s, const std::string& m, uint32_t d) {
        got.push_back({s, m, d});
    };
    q.drain(take);

    const std::vector<CapturedWarning> expected = {{Severity::WARNING, "dup text", 8000},
                                                   {Severity::ERROR, "dup text", 8000},
                                                   {Severity::INFO, "third", 8000},
                                                   {Severity::WARNING, "sticky", 0}};
    REQUIRE(got.size() == expected.size());
    for (size_t i = 0; i < expected.size(); ++i) {
        CAPTURE(i);
        CHECK(got[i].severity == expected[i].severity);
        CHECK(got[i].message == expected[i].message);
        CHECK(got[i].duration_ms == expected[i].duration_ms);
    }

    q.drain(take);
    CHECK(got.size() == expected.size());
}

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

TEST_CASE("PendingStartupWarnings: warns once per overflow, again after a drain",
          "[startup_warnings]") {
    auto& q = PendingStartupWarnings::instance();
    q.clear();
    LogCapture log(512);
    const auto overflow = [&q](const std::string& prefix) {
        for (int i = 0; i < 80; i++) {
            q.enqueue(PendingStartupWarnings::Severity::INFO, prefix + std::to_string(i));
        }
    };

    overflow("a_");
    CHECK(log.count_containing("queue full") == 1);

    q.drain([](PendingStartupWarnings::Severity, const std::string&, uint32_t) {});
    overflow("b_");
    CHECK(log.count_containing("queue full") == 2);
    q.clear();
}
