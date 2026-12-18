// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Cross-test isolation guard.
//
// Many flaky failures in the single-process test binary come from a test that
// mutates PROCESS-GLOBAL state and never restores it: the working directory
// (chdir) or an environment variable (HELIX_DATA_DIR and HELIX_CONFIG_DIR drive
// find_readable()/get_data_dir()). A later test in the same process then can't
// locate assets/config/* and fails with confusing "file not found" symptoms
// (e.g. MacroManager returns 0 macros, default_layout.json falls back to
// hardcoded anchors). These are invisible in isolation and shard-dependent in
// CI.
//
// This listener captures CWD and every environment variable before each
// TEST_CASE and reports any test that leaves them changed, pinpointing the
// leaking test by name, deterministically, in a single run. It does not fail
// the run: scripts/check_env_leaks.py reads the reports after a sweep's shards
// and in the nightly, and any report fails it. grep stderr for
// "[ISOLATION-LEAK]".

#include "../helix_test_fixture.h"
#include "../test_helpers/env_snapshot.h"
#include "../test_helpers/live_thread_count.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/thumbnail_processor_test_access.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "core/http_executor.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "moonraker_client_mock.h"
#include "system/lvgl_thread_check.h"
#include "thumbnail_processor.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <future>
#include <string>
#include <unistd.h>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <libproc.h>
#endif

#include "../catch_amalgamated.hpp"

namespace {

std::string current_cwd() {
    std::array<char, 4096> buf{};
    const char* r = getcwd(buf.data(), buf.size());
    return r ? std::string(r) : std::string("<getcwd-failed>");
}

// Live thread count for this process. A test that spawns a background thread
// (e.g. an hv::EventLoopThread) and does not join it before returning leaks it;
// the loop later fires a callback on freed state and crashes a *different* test
// (UAF in hio_get / a freed observer). This count can't be auto-healed (we can't
// safely kill a thread), but naming the leaking test makes the otherwise-
// nondeterministic crash diagnosable in one run.
//
// Implementation lives in tests/test_helpers/live_thread_count.h so individual
// tests can assert thread-neutrality of a specific operation with the same
// measure this listener uses (prestonbrown/helixscreen#1146, #1212).
//
// The count alone names the test the thread appeared under, which is the
// victim as often as the producer: a pool thread started lazily by whatever
// test happens to reach it first reads the same as a genuine leak. The thread
// identities put a name on the arrival (prestonbrown/helixscreen#1585).
using helix::test::live_thread_count;
using helix::test::live_thread_identities;
using helix::test::ThreadIdentity;

// Count occurrences of `key`, preserving first-seen order.
void tally(std::vector<std::pair<std::string, size_t>>& counts, const std::string& key) {
    auto it = std::find_if(counts.begin(), counts.end(),
                           [&key](const auto& e) { return e.first == key; });
    if (it == counts.end()) {
        counts.emplace_back(key, 1);
    } else {
        ++it->second;
    }
}

// "a, b x3, c" from a tally.
std::string join(const std::vector<std::pair<std::string, size_t>>& counts) {
    std::string detail;
    for (const auto& [key, n] : counts) {
        if (!detail.empty()) {
            detail += ", ";
        }
        detail += key;
        if (n > 1) {
            detail += " x" + std::to_string(n);
        }
    }
    return detail;
}

// "helix-tests[ep_poll]" — the thread's name, and what it is parked in. The
// second half carries the report when every thread in the binary shares the
// process name, which is what happens until something calls pthread_setname_np.
std::string describe(const ThreadIdentity& thread) {
    return thread.wchan.empty() ? thread.name : thread.name + "[" + thread.wchan + "]";
}

// Live thread count with the process-lifetime thumbnail pool's own workers
// subtracted. That pool is elastic by design: workers retire after
// max_idle_time and regrow on the next burst, so the raw count dips and
// recovers across test boundaries with nothing leaking — a recovery landing
// on a test boundary reads as a +1 "leak" that is really the pool returning
// to the size the baseline captured (#1585). Counting beyond the pool keeps
// those transitions out of the comparison while a foreign thread (an event
// loop, a raw spawn) still reads as the +1 it is. Private pools are
// deliberately NOT subtracted: one of those outliving its test is a real
// leak. Returns -1 when the raw count is unavailable.
int live_thread_count_beyond_thumbnail_pool() {
    int count = helix::test::live_thread_count();
    if (count < 0) {
        return count;
    }
    auto pool = ThumbnailProcessorTestAccess::pool(helix::ThumbnailProcessor::instance());
    return count - (pool ? pool->currentThreadNum() : 0);
}

// The threads in `now` whose id is absent from `before`, tallied like the
// producer list: "helix-tests[ep_poll], helix-tests[futex_wait] x3". Empty when
// nothing is new, and when the platform supplies no identities at all.
std::string arrivals_since(const std::vector<ThreadIdentity>& before,
                           const std::vector<ThreadIdentity>& now) {
    std::vector<std::pair<std::string, size_t>> counts;
    for (const auto& thread : now) {
        const bool known = std::any_of(before.begin(), before.end(),
                                       [&thread](const auto& b) { return b.tid == thread.tid; });
        if (!known) {
            tally(counts, describe(thread));
        }
    }
    return join(counts);
}

// Where the process is in the run, one line overwritten at each step, in the
// file HELIX_TEST_PROGRESS_FILE names (the unit sweep sets one per shard and
// scripts/triage_shard.sh reads it). A killed shard's console log cannot say
// this: stdout is block-buffered into a pipe, and Catch2 reports a fatal
// signal only while a case body runs, so a kill anywhere else prints nothing.
//   running <case>   inside the case: its fixture, body or sections
//   after <case>     the case returned; in the post-case checks or between cases
//   run-ended        every case finished; exit-time teardown
void record_progress(const char* state, const std::string& name = {}) {
    static const int fd = [] {
        const char* path = std::getenv("HELIX_TEST_PROGRESS_FILE");
        return path && *path ? ::open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644) : -1;
    }();
    if (fd < 0)
        return;
    std::string line = state;
    if (!name.empty())
        line += " " + name;
    line += "\n";
    // Written over the old line before the old tail is cut, so a kill between
    // the two leaves a complete first line.
    if (::pwrite(fd, line.data(), line.size(), 0) == static_cast<ssize_t>(line.size()))
        (void)::ftruncate(fd, static_cast<off_t>(line.size()));
}

std::string basename(const char* path) {
    std::string p(path);
    size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? p : p.substr(slash + 1);
}

class IsolationListener : public Catch::EventListenerBase {
  public:
    using Catch::EventListenerBase::EventListenerBase;

    void testRunStarting(Catch::TestRunInfo const& /*info*/) override {
        // Install the process default logger BEFORE any worker thread starts.
        // It is the one replacement the test process makes in its own thread:
        // spdlog's default-logger API (spdlog::debug/info/...) reads the
        // registry pointer WITHOUT a lock, so set_default_logger() may never
        // race a logging thread, and none exists yet. Every later replacement
        // (logging::init(), init_early()) runs in a forked child
        // (helix::run_in_forked_child), which has no other thread.
        //
        // Its one sink is the capture hub, which drops records until a capture
        // joins it. A capture that pushed onto this logger's sinks() instead
        // would race every worker thread iterating that unguarded vector.
        auto null_logger = std::make_shared<spdlog::logger>("null", helix::log_capture_hub());
        spdlog::set_default_logger(std::move(null_logger));

        // The first LVGL call made off the LVGL thread aborts the run;
        // HELIX_LVGL_THREAD_CHECK=report logs each call site and carries on.
        helix::lvgl_thread_check::set_mode(
            helix::lvgl_thread_check::mode_from_env(helix::lvgl_thread_check::Mode::Abort));

        // Pre-warm process-wide worker pools ONCE before any per-test thread
        // baseline is captured. ThumbnailProcessor is a Meyer's singleton whose
        // constructor eagerly starts an HThreadPool worker (kMinWorkerThreads=1)
        // that lives for the whole process. The first test to reach a thumbnail
        // fetch (get_thumbnail_cache() -> ThumbnailProcessor::instance()) would
        // otherwise be flagged as "leaking" that thread — a false positive, since
        // a process-lifetime pool thread is not an unjoined per-test thread.
        // Spawning it here folds it into every test's threads_ baseline, so the
        // delta check only catches genuine per-test thread leaks.
        (void)helix::ThumbnailProcessor::instance();

        // And grow that same pool to its steady-state max before the baseline
        // is captured. HThreadPool::commit() grows on demand while a worker is
        // busy, so a test that overlaps two thumbnail tasks (print-select's
        // metadata refresh does) reads the second worker as a per-test leak
        // when it is as process-lifetime as the first. Hold one worker busy
        // while committing a no-op: the commit grows the pool to max, then let
        // both tasks finish.
        //
        // This baseline is the pool's maximum, not a constant. A worker that
        // idles past max_idle_time retires itself, so the count can sit below
        // this between bursts of thumbnail work — which is why the per-test
        // comparison counts threads BEYOND the pool rather than raw: both the
        // retirement dip and the regrowth that follows are pool-internal
        // elasticity, not a leaked thread.
        {
            auto pool = ThumbnailProcessorTestAccess::pool(helix::ThumbnailProcessor::instance());
            std::promise<void> hold;
            auto busy = pool->commit([&hold] { hold.get_future().wait(); });
            auto grow = pool->commit([] {});
            hold.set_value();
            busy.wait();
            grow.wait();
        }

        // Same rationale for the HttpExecutor lanes: fast() (4 workers) and
        // slow() (1 worker) are process-wide pools whose worker threads start
        // lazily on first use and live for the process. The first test to reach
        // an async network/REST call (e.g. EthernetManager::get_info_async ->
        // HttpExecutor::fast().start()) would otherwise be flagged as leaking
        // all 4 fast-lane workers. start_all() is the app-init entry point and
        // start() is idempotent, so warming both lanes here folds their threads
        // into the baseline.
        helix::http::HttpExecutor::start_all();

        // Every MoonrakerClientMock::connect() would otherwise block the test
        // that calls it for the mock's simulated handshake, and no test waits
        // on that pause.
        MoonrakerClientMock::set_connect_delay_ms(0);

        // Record who those pre-warmed threads are, so the first genuine leak is
        // reported as the one name that is not among them.
        known_threads_ = live_thread_identities();
    }

    void testRunEnded(Catch::TestRunStats const& /*stats*/) override {
        record_progress("run-ended");

        // Production teardown calls ObserverGuard::invalidate_all() before LVGL is
        // torn down so surviving singletons release their observers instead of
        // calling lv_observer_delete() on freed state. The test binary has no such
        // hook, so global panel singletons (e.g. PrintStatusPanel) held in
        // function-local statics destruct during __run_exit_handlers and crash in
        // lv_ll_remove (SIGSEGV at exit, after every test passed). Bumping the
        // epoch here makes those at-exit ObserverGuard::reset() calls release
        // safely. No tests run after this point, so skipping the removes is free.
        ObserverGuard::invalidate_all(/*process_exit=*/true);
    }

    void testCaseStarting(Catch::TestCaseInfo const& info) override {
        record_progress("running", info.name);

        // The Config singleton outlives every test, so whatever the previous
        // test left in it — a path pointing at a deleted temp dir, an LED
        // selection, a stale active_printer_id_ — is what this test starts
        // with. Resetting HERE rather than only in HelixTestFixture is what
        // makes the guarantee unconditional: plenty of TEST_CASEs (all of
        // test_led_config.cpp, for one) use no fixture at all.
        helix::test::reset_config_singleton();

        name_ = info.name;
        cwd_ = current_cwd();
        env_ = helix::test::env_snapshot();

        // lv_init() starts LVGL's software render thread, which lives until
        // lv_deinit(). Every case gets LVGL from CacheSandboxListener, and Catch2
        // gives no order between listeners, so bring it up before the baseline:
        // otherwise the first case in a process (and the first after a test that
        // deinitialises LVGL) is reported as leaking that thread.
        lv_init_safe();

        const int raw_threads = helix::test::live_thread_count();
        threads_ = live_thread_count_beyond_thumbnail_pool();

        // Keep the identity snapshot level with the count, so an arrival
        // reported below is one that appeared during THIS test case. The walk
        // costs a file per thread, so it only runs when the set has actually
        // moved since the snapshot — after warm-up that is the rare case, and
        // never on a platform that supplies no identities. Compared against
        // the raw count: identities include the elastic pool's workers.
        if (raw_threads >= 0 && !known_threads_.empty() &&
            static_cast<int>(known_threads_.size()) != raw_threads) {
            known_threads_ = live_thread_identities();
        }
    }

    void testCaseEnded(Catch::TestCaseStats const& stats) override {
        record_progress("after", stats.testInfo->name);

        // Report AND auto-heal: a leaked CWD breaks find_readable() for every
        // later test in the process (cascading "file not found" failures), and
        // so does an environment variable left changed: every later case reads
        // the leaky case's value, and which case runs later is the shard's
        // choice. Restoring here makes both failure classes impossible even if a
        // future test forgets to clean up, while the report ensures the
        // offending test still gets fixed at the source.
        if (cwd_ != current_cwd()) {
            warn("cwd", cwd_, current_cwd());
            (void)chdir(cwd_.c_str());
        }
        const std::vector<std::string> env_now = helix::test::env_snapshot();
        if (const std::vector<std::string> changed = helix::test::env_changed(env_, env_now);
            !changed.empty()) {
            std::fprintf(stderr,
                         "\n[ISOLATION-LEAK] test \"%s\" did not restore: %s (auto-healed)\n",
                         name_.c_str(), join_names(changed).c_str());
            helix::test::env_restore(env_, env_now);
        }

        // A test that returns with callbacks still queued hands them to the NEXT
        // test: HelixTestFixture's ctor drains the queue before the new test
        // body runs. Any subject or observer that died with the leaking test is
        // then walked as freed memory — SIGSEGV in lv_subject_notify /
        // lv_ll_get_next, blamed on whichever innocent test happened to
        // construct a fixture next. Naming the leaker here turns that
        // shard-order-dependent crash into a deterministic report.
        //
        // Report AND auto-heal, like the cwd/env checks above. Heal by DISCARDING,
        // never by draining: this hook runs after the test's fixture has already
        // been destroyed, so executing the callbacks here would be the very
        // use-after-free we are preventing. Draining is only correct inside the
        // owning fixture's destructor body, while its subjects are still alive.
        //
        // Discarding makes the failure class structurally impossible — no test
        // can hand queued work to the next one — while the warning ensures the
        // leaking test still gets fixed at the source.
        // The tags name the producers, which is what makes a report actionable:
        // a tag pointing at a process singleton is benign unflushed work, while
        // one closing over a per-test object is a real UAF awaiting the next drain.
        if (std::vector<helix::ui::UpdateQueueTestAccess::DroppedCallback> dropped =
                helix::ui::UpdateQueueTestAccess::discard_pending(
                    helix::ui::UpdateQueue::instance(), helix::kSubjectReleaseTag);
            !dropped.empty()) {
            // Collapse repeats — a loop-driven test queues the same tag N times —
            // but match tags EXACTLY. A substring test would hide any producer
            // whose tag is a prefix of one already listed.
            std::vector<std::pair<std::string, size_t>> counts;
            std::vector<std::pair<std::string, size_t>> sites;
            for (const auto& d : dropped) {
                tally(counts, d.tag);
                if (d.file != nullptr) {
                    tally(sites, basename(d.file) + ":" + std::to_string(d.line));
                }
            }
            std::fprintf(stderr,
                         "\n[ISOLATION-LEAK] test \"%s\" left %zu queued UpdateQueue "
                         "callback(s); discarded. Producers: %s\n",
                         name_.c_str(), dropped.size(), join(counts).c_str());
            // Untagged producers are anonymous in the line above, and
            // "<untagged> x44" cannot be acted on. The call sites go on their
            // OWN line, with a distinct prefix, so scripts/check_update_queue_leaks.py
            // keeps parsing the report exactly as before — its regex matches the
            // [ISOLATION-LEAK] line only, and the untagged ceiling it enforces
            // must stay keyed on "<untagged>", not on a file:line that moves
            // whenever anything above the call site is edited.
            if (!sites.empty()) {
                std::fprintf(stderr, "[ISOLATION-LEAK-SITES] untagged from: %s\n",
                             join(sites).c_str());
            }
        }

        // Thread leaks can't be healed; settle briefly to avoid flagging a thread
        // that is mid-exit, then report a genuine increase. The comparison is
        // pool-adjusted on both sides (see
        // live_thread_count_beyond_thumbnail_pool), so the settle loop has to
        // re-read the same adjusted count.
        //
        // 2s, not 100ms: a std::thread::join() that has already returned
        // guarantees the target ran to completion, but its entry under
        // /proc/<pid>/task can stay enumerable for a stretch afterward while
        // the kernel finishes reaping it, and a full sharded run's CPU
        // oversubscription (every shard contending for the same cores)
        // stretches that window well past 100ms often enough to misreport a
        // thread that has already, correctly, joined. The loop exits the
        // moment the count settles, so this only costs wall-clock time on
        // the rare case that already has an elevated count to explain; the
        // common, already-settled case pays one comparison.
        int now = live_thread_count_beyond_thumbnail_pool();
        if (threads_ >= 0 && now > threads_) {
            for (int i = 0; i < 400 && live_thread_count_beyond_thumbnail_pool() > threads_; ++i) {
                usleep(5000); // up to 2s for a joined thread's task to clear
            }
            now = live_thread_count_beyond_thumbnail_pool();
            if (now > threads_) {
                // Sampled here and nowhere else in the per-case path: naming
                // the arrival is worth a file per thread once a leak is already
                // proven, and nothing at all for the ~14000 cases that pass.
                std::vector<ThreadIdentity> live = live_thread_identities();
                const std::string arrived = arrivals_since(known_threads_, live);
                if (!live.empty()) {
                    known_threads_ = std::move(live);
                }
                if (arrived.empty()) {
                    // No /proc: the count is the whole report.
                    std::fprintf(stderr,
                                 "\n[ISOLATION-LEAK] test \"%s\" leaked %d thread(s): %d -> %d "
                                 "(it runs during later tests and during exit-handler teardown)\n",
                                 name_.c_str(), now - threads_, threads_, now);
                } else {
                    std::fprintf(stderr,
                                 "\n[ISOLATION-LEAK] test \"%s\" leaked %d thread(s): %d -> %d, "
                                 "new: %s "
                                 "(it runs during later tests and during exit-handler teardown)\n",
                                 name_.c_str(), now - threads_, threads_, now, arrived.c_str());
                }
            }
        }
    }

  private:
    void warn(const char* what, const std::string& before, const std::string& after) {
        std::fprintf(stderr,
                     "\n[ISOLATION-LEAK] test \"%s\" did not restore %s: \"%s\" -> \"%s\" "
                     "(auto-healed)\n",
                     name_.c_str(), what, before.c_str(), after.c_str());
    }

    static std::string join_names(const std::vector<std::string>& names) {
        std::string joined;
        for (const auto& n : names) {
            joined += joined.empty() ? "" : ", ";
            joined += n;
        }
        return joined;
    }

    std::string name_;
    std::string cwd_;
    /// Every variable as it was before the case, as env_snapshot() writes it.
    std::vector<std::string> env_;
    int threads_ = -1;
    /// Every thread the listener has already accounted for. Empty where the
    /// platform has no /proc, which turns the report back into count-only.
    std::vector<ThreadIdentity> known_threads_;
};

} // namespace

CATCH_REGISTER_LISTENER(IsolationListener)
