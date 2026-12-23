// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "helix_thread.h"

#include <atomic>

#include "../catch_amalgamated.hpp"

#ifdef __linux__
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace {
int current_thread_nice() {
    return ::getpriority(PRIO_PROCESS, static_cast<id_t>(::syscall(SYS_gettid)));
}
} // namespace

TEST_CASE("make_background_thread lowers its own thread and nothing else", "[thread_priority]") {
    const int spawner = current_thread_nice();
    if (spawner >= helix::kBackgroundThreadNice) {
        SKIP("the test runner itself already runs at nice " << spawner);
    }

    std::atomic<int> background_nice{-100};
    helix::make_background_thread([&] { background_nice = current_thread_nice(); }).join();
    CHECK(background_nice.load() == helix::kBackgroundThreadNice);
    // Per-thread, not per-process: the UI thread that spawned it keeps its priority.
    CHECK(current_thread_nice() == spawner);

    std::atomic<int> plain_nice{-100}, lowered_nice{-100};
    std::atomic<bool> first{false}, second{false};
    helix::make_thread([&] {
        plain_nice = current_thread_nice();
        first = helix::lower_current_thread_priority();
        second = helix::lower_current_thread_priority(); // idempotent
        lowered_nice = current_thread_nice();
    }).join();
    CHECK(plain_nice.load() == spawner);
    CHECK(first.load());
    CHECK(second.load());
    CHECK(lowered_nice.load() == helix::kBackgroundThreadNice);
}
#else
TEST_CASE("make_background_thread lowers its own thread and nothing else", "[thread_priority]") {
    SKIP("per-thread nice is Linux-only");
}
#endif
