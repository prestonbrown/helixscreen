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

// Subscriptions and method handlers

TEST_CASE("a message reaches exactly the subscribers and handlers still registered",
          "[connection][edge_cases][eventloop][slow]") {
    MoonrakerClient client;
    MoonrakerClientTestAccess::install_ws_callbacks(client);
    int first = 0, second = 0, third = 0, kept = 0, removed = 0;

    CHECK(client.register_notify_update(nullptr) == kInvalidSubscriptionId);
    const SubscriptionId id1 = client.register_notify_update([&](const json&) { ++first; });
    const SubscriptionId id2 = client.register_notify_update([&](const json&) { ++second; });
    const SubscriptionId id3 = client.register_notify_update([&](const json&) { ++third; });
    REQUIRE(id1 != kInvalidSubscriptionId);
    CHECK(id2 > id1);
    CHECK(id3 > id2);
    const char* gcode = "notify_gcode_response";
    client.register_method_callback(gcode, "kept", [&](const json&) { ++kept; });
    client.register_method_callback(gcode, "removed", [&](const json&) { ++removed; });

    const auto deliver = [&client] {
        client.onmessage(R"({"jsonrpc":"2.0","method":"notify_status_update","params":[{},0.0]})");
        client.onmessage(R"({"jsonrpc":"2.0","method":"notify_gcode_response","params":["ok"]})");
    };
    deliver();

    CHECK(client.unsubscribe_notify_update(id2));
    CHECK_FALSE(client.unsubscribe_notify_update(id2));
    CHECK_FALSE(client.unsubscribe_notify_update(kInvalidSubscriptionId));
    CHECK_FALSE(client.unsubscribe_notify_update(999999));
    CHECK(client.unregister_method_callback(gcode, "removed"));
    CHECK_FALSE(client.unregister_method_callback(gcode, "removed"));
    CHECK_FALSE(client.unregister_method_callback(gcode, "never_registered"));
    CHECK_FALSE(client.unregister_method_callback("no_such_method", "kept"));
    deliver();

    CHECK(first == 2);
    CHECK(second == 1);
    CHECK(third == 2);
    CHECK(kept == 2);
    CHECK(removed == 1);

    // Empty names work, a name registered twice is one entry, and the same
    // handler name under two methods is two.
    for (const auto& [method, name] :
         {std::pair{"", "handler"}, std::pair{"method", ""}, std::pair{"method1", "shared"},
          std::pair{"method2", "shared"}}) {
        CAPTURE(method, name);
        client.register_method_callback(method, name, [](const json&) {});
        client.register_method_callback(method, name, [](const json&) {});
    }
    for (const auto& [method, name] :
         {std::pair{"", "handler"}, std::pair{"method", ""}, std::pair{"method1", "shared"},
          std::pair{"method2", "shared"}}) {
        CAPTURE(method, name);
        CHECK(client.unregister_method_callback(method, name));
        CHECK_FALSE(client.unregister_method_callback(method, name));
    }
}

// force_reconnect() Method Tests

TEST_CASE("MoonrakerClient force_reconnect when not connected", "[connection][eventloop][slow]") {
    MoonrakerClient client;

    SECTION("force_reconnect without prior connect logs warning and returns safely") {
        // Should not crash, just log a warning
        REQUIRE_NOTHROW(client.force_reconnect());
    }
}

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

// Destruction has to actually *release* the registered notify callbacks, not merely
// avoid crashing on the way out. The counter below lives in a shared_ptr that each
// of the 10 lambdas copies, so use_count() is direct, non-sanitizer evidence of
// whether the stored std::functions were destroyed with the client: a destructor
// that stashes them anywhere (a static registry, a detached container, a map moved
// aside and never freed) leaves the count above 1 in a plain build.
//
// It dispatches once before teardown, so the check after destruction measures
// cleanup and not a registration that silently overwrote itself.
TEST_CASE("MoonrakerClient client destruction releases notify subscriptions",
          "[connection][cleanup][eventloop][slow]") {
    // Payload with no bed_mesh/toolhead keys, so dispatch_status_update does nothing
    // beyond the callback fan-out we are measuring.
    const json status = {{"extruder", {{"temperature", 25.0}}}};

    auto callback_count = std::make_shared<std::atomic<int>>(0);

    {
        MoonrakerClient client;

        for (int i = 0; i < 10; i++) {
            client.register_notify_update([callback_count](json) { (*callback_count)++; });
        }
        // 10 stored callbacks + this scope's own reference.
        REQUIRE(callback_count.use_count() == 11);

        client.dispatch_status_update(status);
        REQUIRE(callback_count->load() == 10);
    }

    // Sole remaining owner: all 10 stored callbacks went away with the client.
    REQUIRE(callback_count.use_count() == 1);
    // And nothing fired during or after teardown.
    REQUIRE(callback_count->load() == 10);
}
