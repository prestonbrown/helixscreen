// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// TEST_MIRROR_OK: pins HThreadPool itself — the vendored, patched pool in

// TEST_MIRROR_OK: the code under test is libhv as patched by patches/, linked into the app
#include "../test_helpers/fd_floor.h"
#include "core/http_executor.h"
#include "hv/hsocket.h"

#include <hv/hthreadpool.h>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <mutex>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::http::HttpExecutor;
using namespace std::chrono_literals;

TEST_CASE("HttpExecutor: concurrent submits run FIFO on single worker", "[http_executor][slow]") {
    HttpExecutor ex("test", 1);
    ex.start();

    std::mutex order_mu;
    std::vector<int> order;
    std::vector<std::future<void>> futs;

    for (int i = 0; i < 10; ++i) {
        futs.push_back(ex.submit([i, &order_mu, &order]() {
            std::this_thread::sleep_for(2ms);
            std::lock_guard<std::mutex> lk(order_mu);
            order.push_back(i);
        }));
    }
    for (auto& f : futs)
        f.wait();

    REQUIRE(order.size() == 10);
    for (int i = 0; i < 10; ++i) {
        REQUIRE(order[i] == i);
    }

    ex.stop();
}

TEST_CASE("HttpExecutor: stop drains in-flight and breaks pending promises",
          "[http_executor][slow]") {
    HttpExecutor ex("test", 1);
    ex.start();

    // One slow in-flight item that stop() must drain.
    std::promise<void> inflight_started;
    auto started = inflight_started.get_future();
    std::atomic<bool> inflight_done{false};
    auto inflight = ex.submit([&]() {
        inflight_started.set_value();
        std::this_thread::sleep_for(50ms);
        inflight_done.store(true);
    });

    // Queue several more that should get their promises broken by stop().
    std::vector<std::future<void>> pending;
    for (int i = 0; i < 5; ++i) {
        pending.push_back(ex.submit([]() { std::this_thread::sleep_for(50ms); }));
    }

    // stop() drains only an item the worker has already started. The join
    // bound only caps a hang: stop() returns as soon as the worker exits, and
    // the default 2s would detach a starved worker and fail inflight_done.
    REQUIRE(started.wait_for(30s) == std::future_status::ready);
    ex.stop(30s);

    REQUIRE(inflight_done.load()); // In-flight item drained.

    // Pending items get a broken promise — future::wait() returns, but ::get()
    // throws std::future_error(broken_promise).
    int broken = 0;
    for (auto& f : pending) {
        try {
            f.get();
        } catch (const std::future_error&) {
            ++broken;
        }
    }
    REQUIRE(broken == 5);
}

TEST_CASE("HttpExecutor: submit from multiple threads is safe", "[http_executor][slow]") {
    HttpExecutor ex("test", 2);
    ex.start();

    std::atomic<int> count{0};
    std::vector<std::vector<std::future<void>>> futs(4);
    std::vector<std::thread> producers;
    for (int t = 0; t < 4; ++t) {
        producers.emplace_back([&ex, &count, &mine = futs[t]]() {
            for (int i = 0; i < 50; ++i) {
                mine.push_back(ex.submit([&count]() { count.fetch_add(1); }));
            }
        });
    }
    for (auto& t : producers)
        t.join();

    // Every item's own future, not a trailing run_sync: with two workers a
    // later item can finish while an earlier one is still running. get()
    // throws on a dropped item's broken promise.
    int ready = 0;
    for (auto& mine : futs)
        for (auto& f : mine)
            if (f.wait_for(30s) == std::future_status::ready) {
                f.get();
                ++ready;
            }
    REQUIRE(ready == 200);
    REQUIRE(count.load() == 200);

    ex.stop();
}

TEST_CASE("HttpExecutor: on_thread distinguishes separate executor instances",
          "[http_executor][slow]") {
    HttpExecutor a("a", 1);
    HttpExecutor b("b", 1);
    a.start();
    b.start();

    std::atomic<bool> a_sees_a{false}, a_sees_b{false};
    std::atomic<bool> b_sees_a{false}, b_sees_b{false};
    a.run_sync([&]() {
        a_sees_a.store(a.on_thread());
        a_sees_b.store(b.on_thread());
    });
    b.run_sync([&]() {
        b_sees_a.store(a.on_thread());
        b_sees_b.store(b.on_thread());
    });

    REQUIRE(a_sees_a.load());
    REQUIRE_FALSE(a_sees_b.load());
    REQUIRE_FALSE(b_sees_a.load());
    REQUIRE(b_sees_b.load());

    a.stop();
    b.stop();
}

TEST_CASE("HttpExecutor: stop with timeout detaches stuck worker", "[http_executor][slow]") {
    // Controllable block instead of a raw 30s sleep: the worker waits on a
    // shared condition_variable we release at the end of the test: a worker
    // left sleeping would fire during a later test's fixture.
    struct Gate {
        std::mutex mu;
        std::condition_variable cv;
        bool go = false;
    };
    auto gate = std::make_shared<Gate>();

    HttpExecutor ex("test", 1);
    ex.start();

    auto picked_up = std::make_shared<std::promise<void>>();
    auto picked_up_fut = picked_up->get_future();
    (void)ex.submit([gate, picked_up]() {
        picked_up->set_value();
        std::unique_lock<std::mutex> lk(gate->mu);
        gate->cv.wait(lk, [&]() { return gate->go; });
    });
    // Unstarted work is dropped by stop(), not detached.
    REQUIRE(picked_up_fut.wait_for(30s) == std::future_status::ready);

    // stop() should return quickly via the detach path, not block until the
    // worker finishes.
    auto t0 = std::chrono::steady_clock::now();
    ex.stop(50ms);
    auto elapsed = std::chrono::steady_clock::now() - t0;

    // The worker never finishes on its own, so any return is the detach path.
    // The bound sits under the 2s default so a stop() ignoring its argument fails.
    REQUIRE(elapsed < 1500ms);

    // Release the detached worker so it exits cleanly instead of lingering
    // until process teardown. SharedState keeps the mutex/cv alive via the
    // worker's shared_ptr, so re-entering the loop body after the lambda
    // returns is safe even though `ex` may have been destroyed by then.
    {
        std::lock_guard<std::mutex> lk(gate->mu);
        gate->go = true;
    }
    gate->cv.notify_all();
}

TEST_CASE("HttpExecutor: singletons are usable and idempotent", "[http_executor][slow]") {
    HttpExecutor::start_all();
    HttpExecutor::start_all(); // Idempotent.

    std::atomic<int> fast_runs{0};
    std::atomic<int> slow_runs{0};
    HttpExecutor::fast().run_sync([&]() { fast_runs.fetch_add(1); });
    HttpExecutor::slow().run_sync([&]() { slow_runs.fetch_add(1); });
    REQUIRE(fast_runs.load() == 1);
    REQUIRE(slow_runs.load() == 1);

    HttpExecutor::stop_all();
    HttpExecutor::stop_all(); // Idempotent.

    // fast() and slow() are process-wide and nothing else in a test run starts
    // them, so a stopped lane stays stopped for every test ordered after this
    // one. Their submit() then rejects silently - broken promise, work never
    // run, inflight() reading 0 - and a test waiting on async work sees it
    // complete instantly having done nothing. Restart the lanes, and run work
    // on both to prove the restart took.
    HttpExecutor::start_all();
    HttpExecutor::fast().run_sync([&]() { fast_runs.fetch_add(1); });
    HttpExecutor::slow().run_sync([&]() { slow_runs.fetch_add(1); });
    CHECK(fast_runs.load() == 2);
    CHECK(slow_runs.load() == 2);
}

TEST_CASE("HttpExecutor: exception in work item does not kill worker", "[http_executor][slow]") {
    HttpExecutor ex("test", 1);
    ex.start();

    // First item throws.
    auto bad = ex.submit([]() { throw std::runtime_error("boom"); });

    // The future should surface the exception.
    bool got_exc = false;
    try {
        bad.get();
    } catch (const std::runtime_error&) {
        got_exc = true;
    }
    REQUIRE(got_exc);

    // Worker must still be alive and accepting work.
    std::atomic<bool> ran{false};
    ex.run_sync([&]() { ran.store(true); });
    REQUIRE(ran.load());

    ex.stop();
}

TEST_CASE("HttpExecutor: inflight reaches zero only after the item is destroyed",
          "[http_executor][slow]") {
    // inflight() is what wait_idle() polls, so zero is the answer a caller acts
    // on: it starts tearing down objects the finished work touched. That is only
    // safe if the work item itself — its std::function captures and its promise —
    // is already gone when the count drops. A capture that outlives the count is
    // a live reference into whatever the caller is now free to destroy.
    //
    // The probe records inflight() from its own destructor, which runs when the
    // last copy of the lambda dies. Seeing 0 there means the counter went first.
    // A real constructor, not aggregate init: make_shared<Probe>(Probe{...})
    // would copy a temporary and then destroy it, and this destructor has side
    // effects — the stray one fires before the work is even submitted.
    struct Probe {
        HttpExecutor* ex;
        std::atomic<int>* observed;
        std::promise<void>* destroyed;
        Probe(HttpExecutor* e, std::atomic<int>* o, std::promise<void>* d)
            : ex(e), observed(o), destroyed(d) {}
        ~Probe() {
            observed->store(static_cast<int>(ex->inflight()));
            destroyed->set_value();
        }
    };

    HttpExecutor ex("test", 1);
    ex.start();

    std::atomic<int> observed{-1};
    std::promise<void> destroyed;
    auto destroyed_fut = destroyed.get_future();
    std::atomic<bool> ran{false};
    // The lambda is the probe's ONLY owner, so the destructor runs on the worker
    // thread when the work item is released. A reference held here would instead
    // keep it alive until this scope ended, long after the counter had dropped,
    // and the test would report the bug whether or not it was there.
    ex.submit([probe = std::make_shared<Probe>(&ex, &observed, &destroyed), &ran]() {
          ran.store(true);
      }).wait();

    // The future is satisfied before the item is released, so wait for the
    // destructor rather than assuming it has already run. The bound only caps
    // a probe that is never destroyed.
    REQUIRE(ran.load());
    REQUIRE(destroyed_fut.wait_for(30s) == std::future_status::ready);
    REQUIRE(observed.load() == 1); // Still counted as in flight while it died.

    ex.stop();
}

// The service raises the descriptor limit to 65536, so a busy process can hand libhv a
// socket numbered past FD_SETSIZE. Every sync HTTP request connects through
// ConnectTimeout(), which must wait on such a socket without writing outside its stack.

namespace {

// A listener on 127.0.0.1 that accepts one connection.
class OneShotListener {
  public:
    OneShotListener() {
        listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(listen(listen_fd_, 1) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] { serve(); });
    }
    ~OneShotListener() {
        shutdown(listen_fd_, SHUT_RDWR);
        if (thread_.joinable()) {
            thread_.join();
        }
        close(listen_fd_);
    }
    int port() const {
        return port_;
    }

  private:
    void serve() {
        const int conn = accept(listen_fd_, nullptr, nullptr);
        if (conn >= 0) {
            close(conn);
        }
    }

    int listen_fd_ = -1;
    int port_ = 0;
    std::thread thread_;
};

} // namespace

TEST_CASE("libhv: ConnectTimeout returns a connected socket numbered past FD_SETSIZE",
          "[libhv][network][2283]") {
    OneShotListener server;
    // Far enough past FD_SETSIZE that a select() bitmap for it would run hundreds of
    // bytes beyond the fd_set it was given.
    helix::test::FdFloor floor(FD_SETSIZE + 4096);

    const int fd = ConnectTimeout("127.0.0.1", server.port(), 2000);
    REQUIRE(fd >= FD_SETSIZE);
    // Connected: the peer address is readable.
    sockaddr_in peer{};
    socklen_t len = sizeof(peer);
    CHECK(getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &len) == 0);
    CHECK(ntohs(peer.sin_port) == server.port());
    close(fd);
}

// HThreadPool's worker cap must hold under concurrent commits, and a spawn
// that fails must degrade to queuing rather than throwing.
//
// createThread() checks cur_thread_num against max_thread_num before
// spawning, and that check has to be atomic with the increment: two threads
// committing at the same moment can both pass an unlocked check and both
// spawn, running live workers above max_thread_num. ThumbnailProcessor sizes
// its pool to leave headroom for the UI thread on 1-2 core devices, and the
// shutdown-race tests commit from four threads at once, so the growth path
// really is contended (prestonbrown/helixscreen#1585).
//
// A failed spawn is the cap path's problem too: commit() ignores
// createThread()'s return and queues the task either way, so createThread()
// must answer false and leave the task for a live worker. A rethrown EAGAIN
// walks out of commit() into whatever LVGL callback asked for the work, and
// nothing between them catches it (prestonbrown/helixscreen#724).
//
// lib/libhv. No helixscreen header wraps the cap reservation under test;
// include/thumbnail_processor.h only owns an instance of this pool.

#ifdef __linux__
#include <fstream>
#include <string>
#include <sys/resource.h>
#include <system_error>
#endif

#include "../catch_amalgamated.hpp"

namespace {

// Race the growth path the way the print-select metadata refresh does: one
// worker already busy, several threads committing at once. Rounds repeat
// across idle-out retirements because the window only opens while
// cur_thread_num sits below max.
TEST_CASE("HThreadPool never exceeds max threads under concurrent commits",
          "[threading][slow][1585]") {
    constexpr int kMax = 2;
    HThreadPool pool(1, kMax, 100);
    pool.start(1);

    for (int round = 0; round < 12; ++round) {
        // Hold the one worker busy so every storm commit sees idle == 0 and
        // takes the growth path into createThread().
        std::promise<void> gate;
        auto busy = pool.commit([&gate] { gate.get_future().wait(); });

        std::atomic<int> started{0};
        std::vector<std::thread> stormers;
        for (int t = 0; t < 4; ++t) {
            stormers.emplace_back([&] {
                ++started;
                while (started < 4) {
                    std::this_thread::yield();
                }
                for (int i = 0; i < 25; ++i) {
                    pool.commit([] {});
                }
            });
        }
        for (auto& t : stormers) {
            t.join();
        }
        gate.set_value();
        busy.wait();

        // Quiescent read: workers are busy or freshly idle, the 100ms idle-out
        // cannot have retired anyone yet, so the cap verdict is stable here.
        REQUIRE(pool.currentThreadNum() <= kMax);

        // Let the pool idle back down to min so the next round races at
        // cur == min again, re-opening the growth window.
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }

    pool.stop();
}

#ifdef __linux__
// Pin RLIMIT_NPROC at the process's live thread count: the kernel counts
// threads uid-wide, so this process's count is a lower bound of what it
// compares against, and the next pthread_create is guaranteed EAGAIN. That
// makes the spawn failure deterministic without flooding the process with
// threads. Linux-only: RLIMIT_NPROC and /proc/self/status are the levers.
TEST_CASE("commit() queues onto a live worker when the spawn hits EAGAIN",
          "[threading][slow][724]") {
    auto thread_count = [] {
        std::ifstream status("/proc/self/status");
        std::string line;
        while (std::getline(status, line)) {
            if (line.rfind("Threads:", 0) == 0) {
                return std::stoi(line.substr(8));
            }
        }
        return 1;
    };

    // The pool and its one worker must exist before the limit is pinned:
    // start() spawns, and so would EAGAIN under it.
    HThreadPool pool(1, 4, 100);
    pool.start(1);

    // Hold the one worker inside a task so the probe commit sees idle == 0
    // and takes the growth path into createThread().
    std::promise<void> entered;
    std::promise<void> gate;
    auto busy = pool.commit([&entered, &gate] {
        entered.set_value();
        gate.get_future().wait();
    });
    entered.get_future().wait();

    struct rlimit original {};
    REQUIRE(getrlimit(RLIMIT_NPROC, &original) == 0);
    rlimit pinned = original;
    pinned.rlim_cur = thread_count();
    REQUIRE(setrlimit(RLIMIT_NPROC, &pinned) == 0);
    // A failed assertion from here on must not leave the whole test process
    // unable to spawn threads, so restore from a destructor.
    struct RestoreLimit {
        struct rlimit limit;
        ~RestoreLimit() {
            setrlimit(RLIMIT_NPROC, &limit);
        }
    } restore{original};

    // Prove the limit bites before relying on it: a raw spawn must fail. The
    // kernel does not apply RLIMIT_NPROC to root or CAP_SYS_RESOURCE, so as
    // root (the sanitizer container) there is no spawn failure to provoke and
    // nothing here can be tested.
    bool raw_spawn_threw = false;
    try {
        std::thread bystander([] {});
        bystander.join();
    } catch (const std::system_error&) {
        raw_spawn_threw = true;
    }
    if (!raw_spawn_threw) {
        gate.set_value();
        busy.wait();
        pool.stop();
        SKIP("RLIMIT_NPROC does not bind for this process (root or CAP_SYS_RESOURCE)");
    }

    std::future<void> queued;
    bool commit_threw = false;
    try {
        queued = pool.commit([] {});
    } catch (const std::system_error&) {
        commit_threw = true;
    }
    REQUIRE_FALSE(commit_threw);
    REQUIRE(queued.valid());

    gate.set_value();
    busy.wait();
    REQUIRE(queued.wait_for(std::chrono::seconds(5)) == std::future_status::ready);

    pool.stop();
}

TEST_CASE("HttpExecutor: submit from inside work item does not deadlock", "[http_executor][slow]") {
    HttpExecutor ex("test", 1);
    ex.start();

    // Reentrant submit must not deadlock; order is outer-then-inner.
    std::vector<int> order;
    std::mutex order_mu;
    std::future<void> inner_fut;
    auto outer = ex.submit([&]() {
        {
            std::lock_guard<std::mutex> lk(order_mu);
            order.push_back(1);
        }
        // Must NOT call .get()/.wait() on the inner future here — that
        // would self-wait and deadlock. Fire-and-forget is the rule.
        inner_fut = ex.submit([&]() {
            std::lock_guard<std::mutex> lk(order_mu);
            order.push_back(2);
        });
    });

    outer.wait();
    inner_fut.wait();
    REQUIRE(order.size() == 2);
    REQUIRE(order[0] == 1);
    REQUIRE(order[1] == 2);

    ex.stop();
}

#endif

} // namespace
