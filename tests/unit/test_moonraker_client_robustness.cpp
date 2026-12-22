// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_client.h"
#include "../../include/moonraker_error.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
/**
 * MoonrakerClient robustness: a throwing notify callback cannot take down
 * dispatch_status_update, and a dial to an unroutable address (TEST-NET-1)
 * walks CONNECTING -> DISCONNECTED once its connect timeout expires.
 */

using namespace std::chrono;

namespace {

/// Connect timeout for dials to TEST-NET-1 (192.0.2.1), which never answers.
constexpr uint32_t kBlackHoleConnectTimeoutMs = 200;

} // namespace

// Subscription-restricted-null safety
//
// Background: Moonraker delivers JSON null for subscribed fields the underlying
// Klipper object lacks. nlohmann::json::value("k", default) and unguarded
// .get<T>() throw type_error.302 on null. dispatch_status_update is the
// initial-subscription apply path that runs synchronously on the main thread
// (Application::on_discovery_complete), where a throwing callback would unwind
// into main()'s top-level catch and exit 134. The dispatch path wraps each
// callback in try/catch so a single rogue parser cannot crash the app.

TEST_CASE("MoonrakerClient::dispatch_status_update absorbs throwing callbacks",
          "[connection][regression][subscription-null]") {
    // Build a client without connecting — dispatch_status_update is callable
    // standalone since it just walks the registered notify callbacks.
    MoonrakerClient client;

    int good_calls = 0;
    bool bad_call_attempted = false;

    // First callback throws (simulates a parser hitting JSON null)
    client.register_notify_update([&bad_call_attempted](const json& /*notif*/) {
        bad_call_attempted = true;
        throw nlohmann::json::type_error::create(302, "type must be number, but is null", nullptr);
    });
    // Second callback is well-behaved — must still fire after the first throws
    client.register_notify_update([&good_calls](const json& /*notif*/) { ++good_calls; });

    // dispatch_status_update wraps a status payload as notify_status_update
    // and walks the notify_callbacks_ map. The throw must not escape this
    // loop: it is caught and logged, and the second cb fires.
    json status = {{"some_object", {{"some_field", nullptr}}}};
    REQUIRE_NOTHROW(client.dispatch_status_update(status));
    REQUIRE(bad_call_attempted);
    REQUIRE(good_calls == 1);
}

// Connection State Transitions

TEST_CASE("a dial that never answers goes CONNECTING then DISCONNECTED",
          "[connection][edge][state][priority4][eventloop][slow]") {
    // Declared before the client: its loop thread writes these until the client is destroyed.
    std::mutex mutex;
    std::vector<ConnectionState> states;
    MoonrakerClient client; // Owns its loop, so destruction joins the thread.
    client.setReconnect(nullptr);
    client.set_state_change_callback([&](ConnectionState, ConnectionState new_state) {
        std::lock_guard<std::mutex> lock(mutex);
        states.push_back(new_state);
    });

    client.set_connection_timeout(kBlackHoleConnectTimeoutMs);
    client.connect("ws://192.0.2.1:7125/websocket", []() {}, []() {});

    // On a loaded runner the timeout can surface DISCONNECTED well after it is
    // due, so this polls instead of sleeping a fixed time.
    auto reached_disconnected = [&]() {
        std::lock_guard<std::mutex> lock(mutex);
        return !states.empty() && states.back() == ConnectionState::DISCONNECTED;
    };
    auto deadline = steady_clock::now() + milliseconds(15000);
    while (steady_clock::now() < deadline && !reached_disconnected()) {
        std::this_thread::sleep_for(milliseconds(50));
    }

    std::lock_guard<std::mutex> lock(mutex);
    REQUIRE(states.size() >= 2);
    CHECK(states.front() == ConnectionState::CONNECTING);
    CHECK(states.back() == ConnectionState::DISCONNECTED);
}
