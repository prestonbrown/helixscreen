// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// MoonrakerClient subscriptions, method handlers and force_reconnect().

#include "../../include/moonraker_client.h"
#include "../test_helpers/moonraker_client_test_access.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

/**
 * @brief Disconnect a client and stop+join its borrowed EventLoopThread.
 *
 * Declare this AFTER the client it guards: reverse declaration order then runs
 * the disconnect and the join while both the client and the loop are still
 * alive, which is the ordering these tests need.
 *
 * The point of doing it in a destructor rather than inline is that a failing
 * REQUIRE throws. Teardown written at the end of the test body only runs when
 * every assertion above it passed, so one local failure leaves the loop thread
 * running with a reconnect timer armed on a client that is about to be
 * destroyed — and the SIGSEGV then lands in hio_get during some unrelated test
 * later in the run. RAII keeps a failure local to the test that caused it.
 *
 * Note this cannot help a fatal signal: SIGSEGV does not unwind, so a crash
 * inside the body still skips teardown. It bounds the assertion-failure case.
 */
struct BorrowedEventLoopGuard {
    MoonrakerClient* client;
    std::shared_ptr<hv::EventLoopThread> loop_thread;

    ~BorrowedEventLoopGuard() {
        if (client != nullptr) {
            client->disconnect();
        }
        if (loop_thread) {
            loop_thread->stop(true);
        }
    }
};

// force_reconnect() Method Tests

TEST_CASE("MoonrakerClient force_reconnect state transitions", "[connection][eventloop][slow]") {
    // The state callback runs on the loop thread until the guard below joins
    // it, so what it writes must outlive the guard: declared first, destroyed
    // last.
    std::vector<ConnectionState> state_history;
    std::mutex state_mutex;

    auto loop_thread = std::make_shared<hv::EventLoopThread>();
    loop_thread->start();

    MoonrakerClient client(loop_thread->loop());
    BorrowedEventLoopGuard guard{&client, loop_thread};

    SECTION("force_reconnect transitions through DISCONNECTED state") {
        client.set_state_change_callback(
            [&state_history, &state_mutex]([[maybe_unused]] ConnectionState old_state,
                                           ConnectionState new_state) {
                std::lock_guard<std::mutex> lock(state_mutex);
                state_history.push_back(new_state);
            });

        // Connect to a non-existent server (will fail quickly)
        client.connect("ws://127.0.0.1:19999/websocket", []() {}, []() {});

        std::this_thread::sleep_for(std::chrono::milliseconds(200));

        // Clear history and force reconnect
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            state_history.clear();
        }

        client.force_reconnect();

        // Should go through DISCONNECTED. Polled against a deadline rather than
        // one fixed sleep, which a loaded sanitizer run outlasts.
        auto saw_disconnected = [&state_history, &state_mutex] {
            std::lock_guard<std::mutex> lock(state_mutex);
            return std::find(state_history.begin(), state_history.end(),
                             ConnectionState::DISCONNECTED) != state_history.end();
        };
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!saw_disconnected() && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(saw_disconnected());
    }

    // force_reconnect() above scheduled a reconnect timer; BorrowedEventLoopGuard
    // disarms it and joins the loop before `client` destructs.
}

// Thread Safety Tests

TEST_CASE("threads can subscribe and unsubscribe at the same time",
          "[connection][thread_safety][eventloop][slow]") {
    MoonrakerClient client;
    std::vector<SubscriptionId> ids(100);
    std::atomic<int> unsubscribed{0};
    std::vector<std::thread> threads;

    for (int t = 0; t < 10; t++) {
        threads.emplace_back([&client, &ids, &unsubscribed, t]() {
            for (int i = 0; i < 10; i++) {
                const int index = t * 10 + i;
                ids[index] = client.register_notify_update([](json) {});
                if (i % 2 == 1) {
                    unsubscribed += client.unsubscribe_notify_update(ids[index]) ? 1 : 0;
                }
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    CHECK(unsubscribed == 50);
    std::set<SubscriptionId> unique_ids(ids.begin(), ids.end());
    unique_ids.erase(kInvalidSubscriptionId);
    CHECK(unique_ids.size() == 100);
}
