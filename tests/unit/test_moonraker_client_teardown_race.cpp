// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_client_teardown_race.cpp
 * @brief Client teardown against the event loop (#1212) and a running callback
 *
 * libhv arms an auto-reconnect timer whenever a connect attempt fails, and
 * never stores its TimerID, so nothing can cancel it. Two consequences,
 * one test each:
 *
 * 1. The armed timer calls TcpClientEventLoopTmpl::startConnect() on the event
 *    loop thread long after the client has been disconnected.
 *
 * 2. startConnect() -> createsocket() calls hio_get(loop_->loop(), fd), and a
 *    loop that has stopped hands out a NULL hloop_t*: hv::EventLoop::run()
 *    clears it once hloop_run() has returned. A connect() issued after that
 *    dereferences the null hloop:
 *
 *      thread #9, EXC_BAD_ACCESS (code=1, address=0x130)
 *      frame #0: hio_get + 28
 *      ->  ldr x8, [x0, #0x130]        ; x0 == NULL, 0x130 == loop->ios.maxsize
 *
 * Reachable outside tests: ~MoonrakerClient stops and joins the loop the same
 * way, so a connect() issued from another thread while the client is
 * destroyed meets the stopped loop.
 */

#include "../../include/moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/moonraker_client_test_access.h"

#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

// A port nothing listens on, so connect() fails fast and libhv arms its
// auto-reconnect timer. Deliberately distinct from the 19999 other client
// tests share, so a stray listener there cannot influence these.
constexpr const char* kDeadUrl = "ws://127.0.0.1:19997/websocket";

// MoonrakerClient's reconnect_min_delay_ms_ default (moonraker_client.cpp).
constexpr int kReconnectMinDelayMs = 200;

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "MoonrakerClient connect() on a stopped event loop does not deref a null hloop",
                 "[connection][eventloop][1212]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();

    MoonrakerClient client(loop_thread->loop());

    // Stop the loop FIRST and wait for its thread: hv::EventLoop::run() clears
    // the hloop_t* once hloop_run() has returned (evpp/EventLoop.h).
    loop_thread->stop(true);
    // Precondition: the loop is gone.
    REQUIRE(loop_thread->loop()->loop() == nullptr);

    // Reaches createsocket() -> hio_get(NULL, fd). Without the null guard this
    // is the SIGSEGV above, so a failure kills the process rather than
    // failing the assertion.
    int rc = client.connect(kDeadUrl, []() {}, []() {});

    REQUIRE(rc < 0);
    REQUIRE(client.get_connection_state() != ConnectionState::CONNECTED);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "MoonrakerClient disconnect() stops a pending libhv auto-reconnect timer",
                 "[connection][eventloop][slow][1212]") {
    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();

    MoonrakerClient client(loop_thread->loop());

    client.connect(kDeadUrl, []() {}, []() {});

    // Long enough for the connect to be refused and libhv to arm the retry,
    // short enough that the retry has not yet fired.
    std::this_thread::sleep_for(std::chrono::milliseconds(kReconnectMinDelayMs / 2));

    client.disconnect();
    const hv::WebSocketChannel* channel_at_disconnect = client.channel.get();

    // Well past the retry delay. A live timer runs startConnect(), whose
    // createsocket() installs a brand-new channel — observable proof that the
    // cancelled reconnect ran anyway.
    std::this_thread::sleep_for(std::chrono::milliseconds(kReconnectMinDelayMs * 3));

    CHECK(client.channel.get() == channel_at_disconnect);
    CHECK(client.get_connection_state() == ConnectionState::DISCONNECTED);

    loop_thread->stop(true);
}

// disconnect() drops the WebSocket but does not retire the client. It takes the
// callback lifecycle lock with a bounded wait, so a running callback delays it
// without parking the UI thread for good.
TEST_CASE("disconnect()'s callback drain is bounded by a running callback, not blocked by it",
          "[moonraker][connection][reconnect][disconnect][1474][slow]") {
    using namespace std::chrono;

    MoonrakerClient client;

    std::atomic<bool> holding{false};
    std::atomic<bool> release{false};
    std::thread holder([&] {
        auto lk = MoonrakerClientTestAccess::hold_callback_lock(client);
        holding.store(true);
        while (!release.load()) {
            std::this_thread::sleep_for(milliseconds(2));
        }
    });
    while (!holding.load()) {
        std::this_thread::sleep_for(milliseconds(1));
    }

    // disconnect() runs on its own thread: a shared_mutex is not upgradeable, so the
    // holder cannot be the thread that calls it. The future is the failure channel — an
    // unbounded drain would park here forever rather than reporting anything.
    auto elapsed_ms = std::async(std::launch::async, [&] {
        auto started = steady_clock::now();
        client.disconnect();
        return duration_cast<milliseconds>(steady_clock::now() - started).count();
    });

    const auto status = elapsed_ms.wait_for(seconds(30));

    // Release the holder before asserting, so a failure reports instead of hanging.
    release.store(true);
    holder.join();

    REQUIRE(status == std::future_status::ready);
    const auto waited = elapsed_ms.get();

    // It waits for the callback to finish...
    REQUIRE(waited >= 1000);
    // ...and then proceeds anyway, because a UI thread parked in pthread_rwlock_wrlock
    // is a lit screen that ignores touch.
    REQUIRE(waited < 20000);
}
