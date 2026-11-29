// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_event_loop_stop_race.cpp
 * @brief hv::EventLoop::stop() called from another thread while the loop
 *        thread is still running callbacks.
 *
 * The loop's callbacks read the loop (isInLoopThread(), tid(), and every
 * post), so stop() must not take the loop away from under them. The data race
 * itself only ThreadSanitizer sees; patches/libhv-eventloop-stop-race.patch
 * names it. These cases go red on an unpatched libhv and clean with the
 * patch. In a plain build they pin the behavior around it: a callback may
 * post, a handle's close callback may call back into the loop while the loop
 * tears itself down, a second stop() is harmless, and a stopped loop stays
 * stopped.
 */

// TEST_MIRROR_OK: exercises patches/libhv-eventloop-stop-race.patch, which has
//                 no HelixScreen header to include
#include "hv/EventLoop.h"
#include "hv/EventLoopThread.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

using Clock = std::chrono::steady_clock;

/// True once @p pred holds, false after two seconds.
template <typename Pred> bool soon(Pred pred) {
    const auto deadline = Clock::now() + std::chrono::seconds(2);
    while (!pred()) {
        if (Clock::now() > deadline) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
    return true;
}

/// A loop whose timer callback is long enough for another thread to stop the
/// loop while it is running. The callback says so: inside is true from its
/// first line to its last, and it reads the loop throughout.
class BusyLoop {
  public:
    BusyLoop() {
        thread_ = std::make_unique<hv::EventLoopThread>();
        thread_->start(true, [this]() -> int {
            thread_->loop()->setInterval(1, [this](hv::TimerID) { tick(); });
            return 0;
        });
    }

    ~BusyLoop() {
        thread_->stop();
        thread_->join();
    }

    hv::EventLoopThread& thread() {
        return *thread_;
    }

    std::atomic<bool> inside{false};
    std::atomic<int> ticks{0};

  private:
    void tick() {
        inside.store(true);
        hv::EventLoop* loop = thread_->loop().get();
        for (int i = 0; i < 200; ++i) {
            (void)loop->isInLoopThread();
            (void)loop->tid();
            loop->queueInLoop([]() {});
        }
        ticks.fetch_add(1);
        inside.store(false);
    }

    std::unique_ptr<hv::EventLoopThread> thread_;
};

} // namespace

TEST_CASE("EventLoop: stop() from another thread leaves the loop thread its loop",
          "[libhv][event_loop_stop][eventloop][threading]") {
    for (int round = 0; round < 30; ++round) {
        BusyLoop busy;
        // The stop lands inside a callback, where the loop thread is reading
        // the loop.
        REQUIRE(soon([&] { return busy.inside.load(); }));
        busy.thread().stop();
        busy.thread().join();
        CHECK(busy.thread().loop()->isStopped());
        CHECK(busy.thread().loop()->loop() == nullptr);
    }
}

TEST_CASE("EventLoop: other threads can keep posting while the loop stops",
          "[libhv][event_loop_stop][eventloop][threading]") {
    BusyLoop busy;
    REQUIRE(soon([&] { return busy.ticks.load() > 0; }));

    std::atomic<bool> posting{true};
    std::atomic<int> posted{0};
    std::atomic<int> ran{0};
    std::vector<std::thread> posters;
    for (int p = 0; p < 2; ++p) {
        posters.emplace_back([&]() {
            while (posting.load()) {
                busy.thread().loop()->queueInLoop([&ran]() { ran.fetch_add(1); });
                posted.fetch_add(1);
            }
        });
    }

    busy.thread().stop();
    busy.thread().join();
    posting.store(false);
    for (auto& poster : posters) {
        poster.join();
    }

    // Every event that ran was posted; the rest were dropped with the loop.
    CHECK(ran.load() <= posted.load());
    CHECK(busy.thread().loop()->loop() == nullptr);
}

TEST_CASE("EventLoop: a callback posts an event from the loop thread and the loop runs it",
          "[libhv][event_loop_stop][eventloop]") {
    auto thread = std::make_unique<hv::EventLoopThread>();
    std::atomic<bool> ran{false};
    thread->start(true, [&]() -> int {
        thread->loop()->setTimeout(1, [&](hv::TimerID) {
            // From inside a callback, on the loop thread.
            thread->loop()->queueInLoop([&]() { ran.store(true); });
        });
        return 0;
    });

    REQUIRE(soon([&] { return ran.load(); }));

    thread->stop();
    thread->join();
    CHECK(ran.load());
}

TEST_CASE("EventLoop: a second stop() is harmless, during the wind-down and after",
          "[libhv][event_loop_stop][eventloop]") {
    BusyLoop busy;
    REQUIRE(soon([&] { return busy.ticks.load() > 0; }));

    busy.thread().stop();
    busy.thread().stop();
    busy.thread().loop()->stop();
    busy.thread().join();

    busy.thread().stop();
    busy.thread().loop()->stop();
    busy.thread().loop()->queueInLoop([]() {});
    CHECK(busy.thread().loop()->isStopped());
    CHECK(busy.thread().loop()->loop() == nullptr);
}

TEST_CASE("EventLoop: a loop that never ran is freed by stop()",
          "[libhv][event_loop_stop][eventloop]") {
    hv::EventLoop loop;
    REQUIRE(loop.loop() != nullptr);

    loop.stop();

    CHECK(loop.loop() == nullptr);
    loop.stop();
    loop.queueInLoop([]() {});
    CHECK(loop.loop() == nullptr);
}

TEST_CASE("EventLoop: a loop that stopped does not run again",
          "[libhv][event_loop_stop][eventloop]") {
    auto loop = std::make_shared<hv::EventLoop>();
    std::atomic<bool> ran_twice{false};
    std::thread runner([&]() {
        loop->run();
        // run() again on a stopped loop returns at once.
        loop->setTimeout(1, [&](hv::TimerID) { ran_twice.store(true); });
        loop->run();
    });
    REQUIRE(soon([&] { return loop->isRunning(); }));
    loop->stop();
    runner.join();

    CHECK(loop->isStopped());
    CHECK(loop->loop() == nullptr);
    CHECK_FALSE(ran_twice.load());
}

TEST_CASE("EventLoop: a close callback in the loop's teardown can call back into the loop",
          "[libhv][event_loop_stop][eventloop]") {
    // When the loop ends, libhv frees the handles still open, and each one's
    // close callback runs right there on the loop thread. A callback that
    // asks the loop something, or posts to it, must get an answer, not block.
    struct Teardown {
        hv::EventLoopThread* thread = nullptr;
        int fd = -1;
        std::atomic<bool> registered{false};
        std::atomic<bool> closed{false};
        std::atomic<bool> closed_in_loop_thread{false};
        std::atomic<bool> queued_ran{false};
        std::atomic<hloop_t*> loop_at_close{nullptr};
    } state;

    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    auto thread = std::make_unique<hv::EventLoopThread>();
    state.thread = thread.get();
    state.fd = fds[0];
    thread->start(true, [&]() -> int {
        hio_t* io = hio_get(thread->loop()->loop(), state.fd);
        if (io == nullptr) {
            return -1;
        }
        hio_set_context(io, &state);
        hio_setcb_close(io, [](hio_t* io) {
            auto* state = static_cast<Teardown*>(hio_context(io));
            hv::EventLoop* loop = state->thread->loop().get();
            state->closed_in_loop_thread = loop->isInLoopThread();
            // Dropped: nothing runs the loop any more.
            loop->queueInLoop([state]() { state->queued_ran = true; });
            state->loop_at_close = loop->loop();
            state->closed = true;
        });
        hio_read_start(io);
        state.registered = true;
        return 0;
    });
    REQUIRE(soon([&] { return state.registered.load(); }));

    // Nothing closed the handle before the stop, so its close callback is
    // left to the teardown.
    CHECK_FALSE(state.closed.load());
    thread->stop();
    thread->join();

    CHECK(state.closed.load());
    CHECK_FALSE(state.closed_in_loop_thread.load());
    CHECK(state.loop_at_close.load() == nullptr);
    CHECK_FALSE(state.queued_ran.load());
    ::close(fds[1]);
}

TEST_CASE("EventLoop: the loop thread is still the loop thread while its own stop winds down",
          "[libhv][event_loop_stop][eventloop]") {
    // A callback that stops its own loop must not join it. BeltStreamClient
    // tells those two cases apart with isInLoopThread(), so that has to stay
    // true until the loop thread has left the loop.
    auto thread = std::make_unique<hv::EventLoopThread>();
    std::atomic<bool> stopped_from_loop{false};
    std::atomic<bool> was_in_loop_thread{false};
    std::atomic<bool> loop_already_gone{false};
    thread->start(true, [&]() -> int {
        thread->loop()->setTimeout(1, [&](hv::TimerID) {
            thread->stop();
            was_in_loop_thread = thread->loop()->isInLoopThread();
            loop_already_gone = thread->loop()->loop() == nullptr;
            stopped_from_loop = true;
        });
        return 0;
    });
    REQUIRE(soon([&] { return stopped_from_loop.load(); }));
    thread->join();

    CHECK(was_in_loop_thread.load());
    CHECK_FALSE(loop_already_gone.load());
    CHECK_FALSE(thread->loop()->isInLoopThread());
    CHECK(thread->loop()->loop() == nullptr);
}

TEST_CASE("EventLoop: pause() and resume() from another thread hold and release the loop",
          "[libhv][event_loop_stop][eventloop]") {
    BusyLoop busy;
    REQUIRE(soon([&] { return busy.ticks.load() > 0; }));

    busy.thread().loop()->pause();
    CHECK(busy.thread().loop()->isPause());
    // The pause takes effect after the tick that is running, so the count is
    // watched until it stands still: six samples in a row agree.
    int held = busy.ticks.load();
    int still_for = 0;
    const auto deadline = Clock::now() + std::chrono::seconds(3);
    while (still_for < 6 && Clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        if (busy.ticks.load() == held) {
            ++still_for;
        } else {
            still_for = 0;
            held = busy.ticks.load();
        }
    }
    REQUIRE(still_for == 6);

    busy.thread().loop()->resume();
    CHECK(busy.thread().loop()->isRunning());
    REQUIRE(soon([&] { return busy.ticks.load() > held; }));
}

TEST_CASE("EventLoopThread: stop(true) waits for a loop that is already tearing itself down",
          "[libhv][event_loop_stop][eventloop][threading]") {
    // The loop ends from its own thread here, so EventLoopThread::stop() is never
    // the one that asks. EventLoop::run() then clears the loop and frees it, and
    // the free runs the close callback of every handle still open. A stop(true)
    // from the owner inside that window must wait for the loop thread: what the
    // callback touches is destroyed right after it returns.
    struct Teardown {
        std::atomic<bool> in_close{false};
        std::atomic<bool> released{false};
        std::atomic<bool> closed{false};
    } state;

    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    auto thread = std::make_unique<hv::EventLoopThread>();
    thread->start(true, [&]() -> int {
        hio_t* io = hio_get(thread->loop()->loop(), fds[0]);
        if (io == nullptr) {
            return -1;
        }
        hio_set_context(io, &state);
        hio_setcb_close(io, [](hio_t* io) {
            auto* state = static_cast<Teardown*>(hio_context(io));
            state->in_close = true;
            // Held until released, three seconds at the most.
            for (int i = 0; i < 3000 && !state->released.load(); ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            state->closed = true;
        });
        hio_read_start(io);
        hv::EventLoopPtr loop = thread->loop();
        loop->setTimeout(1, [loop](hv::TimerID) { loop->stop(); });
        return 0;
    });
    REQUIRE(soon([&] { return state.in_close.load(); }));

    // The callback is released 100 ms from now, whoever is waiting on it.
    struct Releaser {
        std::thread thread;
        ~Releaser() {
            if (thread.joinable()) {
                thread.join();
            }
        }
    } releaser{std::thread([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        state.released = true;
    })};

    thread->stop(true);

    // stop(true) came back while the loop thread was still in the callback.
    CHECK(state.closed.load());

    ::close(fds[1]);
}

TEST_CASE("EventLoopThread: stop(true) waits even when the stop was already asked",
          "[libhv][event_loop_stop][eventloop][threading]") {
    // A first stop() only asks: the loop thread can still be inside a callback.
    std::atomic<bool> in_callback{false};
    std::atomic<bool> callback_done{false};
    auto thread = std::make_unique<hv::EventLoopThread>();
    thread->start(true, [&]() -> int {
        thread->loop()->setTimeout(1, [&](hv::TimerID) {
            in_callback = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
            callback_done = true;
        });
        return 0;
    });

    REQUIRE(soon([&] { return in_callback.load(); }));
    thread->stop();
    thread->stop(true);

    CHECK(callback_done.load());
}

TEST_CASE("EventLoopThread: two threads that both ask to wait both come back",
          "[libhv][event_loop_stop][eventloop][threading]") {
    // A std::thread joins once. Both ask while the loop thread is still inside
    // its callback, so both find a thread to wait for.
    std::atomic<bool> in_callback{false};
    auto thread = std::make_unique<hv::EventLoopThread>();
    thread->start(true, [&]() -> int {
        thread->loop()->setTimeout(1, [&](hv::TimerID) {
            in_callback = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(400));
        });
        return 0;
    });
    REQUIRE(soon([&] { return in_callback.load(); }));

    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    std::atomic<int> returned{0};
    std::vector<std::thread> waiters;
    for (int i = 0; i < 2; ++i) {
        waiters.emplace_back([&]() {
            ready.fetch_add(1);
            while (!go.load()) {
                std::this_thread::yield();
            }
            thread->stop(true);
            returned.fetch_add(1);
        });
    }
    while (ready.load() < 2) {
        std::this_thread::yield();
    }
    go = true;
    for (auto& waiter : waiters) {
        waiter.join();
    }

    CHECK(returned.load() == 2);
}

TEST_CASE("EventLoopThread: is_loop_thread() stays true while the loop's own teardown runs",
          "[libhv][event_loop_stop][eventloop]") {
    // A stop from a loop callback must leave its join to the owner, and the
    // loop's own isInLoopThread() already answers false inside the teardown.
    struct Teardown {
        hv::EventLoopThread* thread = nullptr;
        std::atomic<bool> registered{false};
        std::atomic<bool> in_loop_thread{false};
    } state;

    int fds[2];
    REQUIRE(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    auto thread = std::make_unique<hv::EventLoopThread>();
    state.thread = thread.get();
    thread->start(true, [&]() -> int {
        hio_t* io = hio_get(thread->loop()->loop(), fds[0]);
        if (io == nullptr) {
            return -1;
        }
        hio_set_context(io, &state);
        hio_setcb_close(io, [](hio_t* io) {
            auto* state = static_cast<Teardown*>(hio_context(io));
            state->in_loop_thread = state->thread->is_loop_thread();
        });
        hio_read_start(io);
        state.registered = true;
        return 0;
    });
    REQUIRE(soon([&] { return state.registered.load(); }));
    CHECK_FALSE(thread->is_loop_thread());

    thread->stop(true);
    thread->join();

    CHECK(state.in_loop_thread.load());
    CHECK_FALSE(thread->is_loop_thread());
    ::close(fds[1]);
}
