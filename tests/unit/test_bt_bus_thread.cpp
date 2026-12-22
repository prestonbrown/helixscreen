// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Unit tests for helix::bluetooth::BusThread — the single-threaded owner of an
// sd_bus* connection. Tests exercise lifecycle, serialization, and shutdown
// semantics without requiring a real BlueZ/D-Bus stack.
//
// Bus acquisition: tests construct BusThread with nullptr. A null bus is a
// legal configuration meaning "no bus, idle worker" — the loop runs and
// processes queued work items but skips all sd_bus_* calls. This lets the
// tests exercise the work-queue, lifecycle, and serialization logic — which
// is what the plan calls for. Full D-Bus behaviour is covered by integration
// tests against real BlueZ on target hardware.
//
// Source inclusion: we compile bt_bus_thread.cpp directly into this translation
// unit (same pattern as test_ui_switch.cpp) because src/bluetooth/*.cpp is
// excluded from APP_SRCS (built into the libhelix-bluetooth.so plugin instead).
//
// Platform guard: the Bluetooth plugin only builds on Linux with libsystemd-dev
// installed (see mk/bluetooth.mk). On macOS and Linux hosts without libsystemd,
// this test compiles to an empty translation unit so `make test` still succeeds.

#include "../catch_amalgamated.hpp"

#if defined(__has_include) && __has_include(<systemd/sd-bus.h>)

#include <atomic>
#include <chrono>
#include <future>
#include <systemd/sd-bus.h>
#include <thread>
#include <vector>

// Include implementation directly — src/bluetooth/ is excluded from APP_SRCS
// (it lives in the Bluetooth plugin .so), so the object isn't available to
// link against for tests.
#include "../../src/bluetooth/bt_bus_thread.cpp"

using helix::bluetooth::BusThread;
using namespace std::chrono_literals;

TEST_CASE("BusThread run_sync blocks until work completes", "[bt][slow]") {
    BusThread bt(nullptr);
    bt.start();

    std::atomic<int> counter{0};
    bt.run_sync([&](sd_bus*) {
        std::this_thread::sleep_for(20ms);
        counter.store(42);
    });
    // run_sync must not return before the work completes.
    REQUIRE(counter.load() == 42);

    bt.stop();
}

TEST_CASE("BusThread serializes interleaved work", "[bt][slow]") {
    BusThread bt(nullptr);
    bt.start();

    std::atomic<int> in_flight{0};
    std::atomic<int> max_concurrent{0};
    std::atomic<int> completed{0};

    constexpr int kThreads = 3;
    constexpr int kPerThread = 20;

    std::vector<std::thread> submitters;
    submitters.reserve(kThreads);

    // Collect futures on the main thread to avoid racing on a shared container.
    std::mutex futures_mu;
    std::vector<std::future<void>> futures;
    futures.reserve(kThreads * kPerThread);

    for (int t = 0; t < kThreads; ++t) {
        submitters.emplace_back([&] {
            for (int i = 0; i < kPerThread; ++i) {
                auto fut = bt.submit([&](sd_bus*) {
                    int now = in_flight.fetch_add(1) + 1;
                    int prev_max = max_concurrent.load();
                    while (now > prev_max && !max_concurrent.compare_exchange_weak(prev_max, now)) {
                        // retry
                    }
                    // Small amount of work to widen the window for any racing work items.
                    std::this_thread::sleep_for(100us);
                    in_flight.fetch_sub(1);
                    completed.fetch_add(1);
                });
                std::lock_guard<std::mutex> lk(futures_mu);
                futures.push_back(std::move(fut));
            }
        });
    }

    for (auto& t : submitters)
        t.join();

    // Drain: run_sync returns only after all previously-queued items run
    // (FIFO order, single worker).
    bt.run_sync([](sd_bus*) {});

    for (auto& f : futures) {
        REQUIRE_NOTHROW(f.get());
    }

    REQUIRE(completed.load() == kThreads * kPerThread);
    REQUIRE(max_concurrent.load() == 1);
    REQUIRE(in_flight.load() == 0);

    bt.stop();
}

TEST_CASE("BusThread stop breaks pending futures", "[bt][slow]") {
    BusThread t(nullptr);
    t.start();

    std::promise<void> started;
    auto slow_running = started.get_future();
    auto slow = t.submit([&started](sd_bus*) {
        started.set_value();
        std::this_thread::sleep_for(100ms);
    });
    auto pending = t.submit([](sd_bus*) {});
    // stop() runs while the worker is still inside the slow item; pending stays queued
    // and gets its promise broken in stop()'s post-join drain. A worker that has not
    // dequeued slow yet when stop() lands breaks slow's promise too.
    REQUIRE(slow_running.wait_for(5s) == std::future_status::ready);
    t.stop();

    REQUIRE_NOTHROW(slow.get());
    REQUIRE_THROWS(pending.get());
}

TEST_CASE("BusThread concurrent start+submit: on_thread never races thread_id_",
          "[bt][bus_thread][slow]") {
    // If the parent wrote thread_id_ after std::thread construction, the
    // worker's first on_thread() check could race with a submit() from another
    // thread calling on_thread() via run_sync(). Here we
    // start the thread and immediately submit work items whose body reads
    // on_thread(); the worker publishes its own id before loop(), so
    // every work item sees on_thread() == true.
    for (int iter = 0; iter < 20; ++iter) {
        BusThread bt(nullptr);
        std::atomic<bool> go{false};
        constexpr int kSubmitters = 4;
        std::vector<std::thread> threads;
        std::atomic<int> on_thread_true{0};
        std::atomic<int> on_thread_total{0};
        std::mutex fm;
        std::vector<std::future<void>> futs;
        for (int i = 0; i < kSubmitters; ++i) {
            threads.emplace_back([&] {
                while (!go.load()) { /* spin */
                }
                auto f = bt.submit([&](sd_bus*) {
                    on_thread_total.fetch_add(1);
                    if (bt.on_thread())
                        on_thread_true.fetch_add(1);
                });
                std::lock_guard<std::mutex> lk(fm);
                futs.push_back(std::move(f));
            });
        }
        bt.start();
        go.store(true);
        for (auto& t : threads)
            t.join();
        for (auto& f : futs)
            REQUIRE_NOTHROW(f.get());
        bt.stop();
        REQUIRE(on_thread_total.load() == kSubmitters);
        REQUIRE(on_thread_true.load() == kSubmitters);
    }
}

TEST_CASE("BusThread submit racing with stop: no orphan tasks", "[bt][bus_thread][slow]") {
    // submit() re-checks running_/stopping_ under mu_: a concurrent stop() could
    // otherwise drain the queue between the check and the emplace, orphaning the
    // new item with a promise that never resolves until ~BusThread. Every future
    // either completes successfully or throws; none hang.
    for (int iter = 0; iter < 50; ++iter) {
        BusThread bt(nullptr);
        bt.start();
        std::vector<std::future<void>> futs;
        std::mutex fm;
        std::atomic<bool> go{false};
        constexpr int kSubmitters = 3;
        std::vector<std::thread> threads;
        for (int i = 0; i < kSubmitters; ++i) {
            threads.emplace_back([&] {
                while (!go.load()) { /* spin */
                }
                for (int j = 0; j < 50; ++j) {
                    try {
                        auto f = bt.submit([](sd_bus*) {});
                        std::lock_guard<std::mutex> lk(fm);
                        futs.push_back(std::move(f));
                    } catch (...) {
                        // submit() doesn't throw, but defensively ignore.
                    }
                }
            });
        }
        go.store(true);
        // Let a few submits land before stopping.
        std::this_thread::sleep_for(1ms);
        bt.stop();
        for (auto& t : threads)
            t.join();
        // Every future must be ready (either fulfilled or exceptional) — no orphans.
        for (auto& f : futs) {
            REQUIRE(f.wait_for(1s) == std::future_status::ready);
            try {
                f.get();
            } catch (const std::runtime_error&) { /* expected post-stop */
            }
        }
    }
}

TEST_CASE("BusThread submit and run_sync inside a work item run inline (no deadlock)",
          "[bt][bus_thread][slow]") {
    // sd_bus dispatch callbacks run on the bus thread. Queueing work they then wait on would
    // block the thread on a promise only it can fulfill.
    BusThread t(nullptr);
    t.start();

    std::atomic<int> inner_ran{0};
    auto outer = t.submit([&](sd_bus*) {
        const std::thread::id outer_tid = std::this_thread::get_id();
        auto inner = t.submit([&](sd_bus*) {
            REQUIRE(std::this_thread::get_id() == outer_tid);
            ++inner_ran;
        });
        // Bound the wait so a regression fails fast instead of hanging the test run.
        REQUIRE(inner.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        REQUIRE_NOTHROW(inner.get());
        t.run_sync([&](sd_bus*) {
            REQUIRE(std::this_thread::get_id() == outer_tid);
            ++inner_ran;
        });
    });
    REQUIRE(outer.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    REQUIRE_NOTHROW(outer.get());
    REQUIRE(inner_ran.load() == 2);

    t.stop();
}

#endif // __has_include(<systemd/sd-bus.h>)
