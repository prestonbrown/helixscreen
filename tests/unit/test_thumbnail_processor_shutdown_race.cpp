// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// ThumbnailProcessor::process_async() raced ThumbnailProcessor::shutdown().
//
// ThreadSanitizer caught it on a real run (#1202, found while chasing #1198):
// `thread_pool_` was null-checked while holding mutex_, the lock was released,
// and only THEN was the pool dereferenced. shutdown() resets that same member
// under that same mutex, so the gap is a use-after-free window on the pool.
//
// The consequence is worse than a plain dangling dereference, because
// HThreadPool::commit() opens with `if (status == STOP) start();`. A commit
// landing after shutdown() therefore RESURRECTS the pool and spawns worker
// threads after teardown — precisely the static-destruction hazard shutdown()
// exists to prevent.
//
// These tests use a private, non-singleton instance (via the TestAccess
// friend). Calling shutdown() on the process-wide ThumbnailProcessor would
// permanently disable thumbnail processing for every later test in the binary.

#include "../helix_test_fixture.h"
#include "../test_helpers/thumbnail_processor_test_access.h"
#include "core/update_queue.h"
#include "thumbnail_processor.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Drains on teardown: process_async()'s callbacks are deferred through the
/// UpdateQueue and would otherwise run in whichever test drains next.
struct ThumbnailRaceFixture : public HelixTestFixture {
    ~ThumbnailRaceFixture() override {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

/// RAII around the friend accessor, so a failing CHECK cannot leak an instance
/// (each one owns a live thread pool).
struct ProcHandle {
    helix::ThumbnailProcessor* p = ThumbnailProcessorTestAccess::make();
    ProcHandle() = default;
    ProcHandle(const ProcHandle&) = delete;
    ProcHandle& operator=(const ProcHandle&) = delete;
    ~ProcHandle() {
        ThumbnailProcessorTestAccess::destroy(p);
    }
    helix::ThumbnailProcessor* operator->() const {
        return p;
    }
    helix::ThumbnailProcessor* get() const {
        return p;
    }
};

/// A tiny but genuinely decodable payload is unnecessary here: every test
/// below is about the shutdown handshake, and do_process() failing on garbage
/// still exercises the commit path. Kept small so the copies are cheap.
std::vector<uint8_t> dummy_png() {
    return std::vector<uint8_t>(64, 0x7F);
}

helix::ThumbnailTarget target_120() {
    helix::ThumbnailTarget t; // color_format already defaults to ARGB8888
    t.width = 120;
    t.height = 120;
    return t;
}

/// shutdown() joins every pool worker, so a worker that missed stop()'s wakeup
/// holds it for the pool's whole idle timeout (60s). Load stretches a clean
/// shutdown to milliseconds, never to this.
constexpr auto kShutdownBound = std::chrono::seconds(10);

/// The racing stopper: waits for `go`, shuts `raw` down, and folds how long
/// that took into `slowest_ms`.
void timed_shutdown(helix::ThumbnailProcessor* raw, const std::atomic<bool>& go,
                    std::atomic<long long>& slowest_ms) {
    while (!go.load(std::memory_order_acquire)) {
    }
    auto t0 = std::chrono::steady_clock::now();
    raw->shutdown();
    long long took =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    long long prev = slowest_ms.load();
    while (took > prev && !slowest_ms.compare_exchange_weak(prev, took)) {
    }
}

} // namespace

TEST_CASE_METHOD(ThumbnailRaceFixture, "every submit after shutdown is refused and queues nothing",
                 "[thumbnail][threading][1202][slow]") {
    ProcHandle proc;
    proc->shutdown();
    proc->shutdown(); // a second call is a no-op, not a double reset

    std::atomic<int> errors{0};
    std::atomic<int> successes{0};
    std::atomic<int> ran{0};
    const auto ok = [&successes](const std::string&) { ++successes; };
    const auto failed = [&errors](const std::string&) { ++errors; };
    proc->process_async(dummy_png(), "after_shutdown.png", target_120(), ok, failed);
    // With no pool the error is synchronous, not deferred through the UpdateQueue.
    CHECK(errors.load() == 1);
    proc->process_file_async(
        // FIXED_TMP_OK: read-only input: the processor is shut down and reads nothing
        "/tmp/whatever.png", "after_shutdown.png", target_120(), ok, failed);
    CHECK(errors.load() == 2);
    proc->submit_test_task([&ran]() { ++ran; });

    // A commit would restart the stopped pool.
    CHECK(proc->pending_tasks() == 0);
    CHECK(successes.load() == 0);
    CHECK(ran.load() == 0);
}

// process_file_async: the read belongs to the worker, not the caller.
//
// ThumbnailCache::process_and_callback() must not slurp the whole PNG on the
// MAIN thread and hand the bytes to process_async(): once per file while a file
// listing populates, scrolling a gcode folder would put a synchronous
// whole-file read on the LVGL loop per card. process_file_async() takes the
// path instead and opens it inside the pool task.

TEST_CASE_METHOD(ThumbnailRaceFixture, "process_file_async opens the file on the worker thread",
                 "[thumbnail][threading][slow]") {
    ProcHandle proc;

    std::atomic<int> errors{0};
    std::atomic<int> successes{0};

    // A path that cannot possibly open. If the read happened on THIS thread the
    // failure would be known by the time the call returns.
    proc->process_file_async(
        "/nonexistent/definitely/not/here.png", "missing.png", target_120(),
        [&successes](const std::string&) { ++successes; },
        [&errors](const std::string&) { ++errors; });

    // Nothing reported yet: the open() has not run on the calling thread. This
    // is the assertion that fails if the read is ever moved back inline.
    CHECK(errors.load() == 0);
    CHECK(successes.load() == 0);

    // The worker runs, fails the open, and reports through the UpdateQueue.
    proc->wait_for_completion();
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(errors.load() == 1);
    CHECK(successes.load() == 0);
}

TEST_CASE_METHOD(ThumbnailRaceFixture, "wait_for_completion is safe against a concurrent shutdown",
                 "[thumbnail][threading][1202]") {
    // wait_for_completion() blocks, so it cannot hold mutex_. It takes a strong
    // reference instead; without that the pool can be freed mid-wait.
    ProcHandle proc;

    for (int i = 0; i < 8; ++i) {
        proc->process_async(
            dummy_png(), "wait_" + std::to_string(i) + ".png", target_120(),
            [](const std::string&) {}, [](const std::string&) {});
    }

    helix::ThumbnailProcessor* raw = proc.get();
    std::thread waiter([raw] { raw->wait_for_completion(); });
    std::thread stopper([raw] { raw->shutdown(); });

    waiter.join();
    stopper.join();

    CHECK(proc->pending_tasks() == 0);
}

TEST_CASE_METHOD(ThumbnailRaceFixture, "submits racing shutdown never use a freed pool",
                 "[thumbnail][threading][1202][slow]") {
    // A submitter that dereferences thread_pool_ outside the lock is a use-after-free when
    // shutdown() lands in the gap, and commit() restarts a stopped pool, leaking workers
    // past teardown. A timing window: every iteration must be clean.
    constexpr int kIterations = 40;
    constexpr int kSubmitters = 4;
    std::atomic<long long> slowest_ms{0};

    for (int iter = 0; iter < kIterations; ++iter) {
        ProcHandle proc;

        helix::ThumbnailProcessor* raw = proc.get();
        // shared_ptr, not a stack local: deferred callbacks can run after this iteration.
        auto resolved = std::make_shared<std::atomic<int>>(0);
        std::atomic<bool> go{false};
        std::vector<std::thread> threads;
        threads.reserve(kSubmitters + 1);

        for (int t = 0; t < kSubmitters; ++t) {
            threads.emplace_back([raw, resolved, &go, t] {
                while (!go.load(std::memory_order_acquire)) {
                }
                for (int i = 0; i < 6; ++i) {
                    // Odd submitters take the other commit() call.
                    if (t % 2) {
                        raw->submit_test_task([resolved]() { ++*resolved; });
                        continue;
                    }
                    raw->process_async(
                        dummy_png(), "race_" + std::to_string(t) + "_" + std::to_string(i) + ".png",
                        target_120(), [resolved](const std::string&) { ++*resolved; },
                        [resolved](const std::string&) { ++*resolved; });
                }
            });
        }

        threads.emplace_back([raw, &go, &slowest_ms] { timed_shutdown(raw, go, slowest_ms); });

        go.store(true, std::memory_order_release);
        for (auto& th : threads) {
            th.join();
        }

        CHECK(proc->pending_tasks() == 0);
        // Drain per iteration so 40 rounds of deferred callbacks do not pile up.
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    INFO("slowest shutdown(): " << slowest_ms.load() << " ms");
    CHECK(slowest_ms.load() < std::chrono::milliseconds(kShutdownBound).count());
}
