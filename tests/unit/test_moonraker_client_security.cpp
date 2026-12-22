// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_client.h"
#include "../../include/moonraker_error.h"

#include <atomic>
#include <chrono>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// Every client here is default-constructed, so it owns its loop and destruction
// joins the loop thread. A client on a supplied hv::EventLoop frees its members
// while that thread still runs (#1146).

TEST_CASE("destroying a client in the middle of connecting releases every callback",
          "[connection][security][uaf][exception][issue357][eventloop][slow]") {
    struct Seen {
        std::atomic<bool> opened{false};
        std::atomic<int> state_changes{0};
        std::atomic<int> refused{0};
    };
    std::vector<std::shared_ptr<Seen>> all;
    std::vector<int> changes_at_destroy;

    for (int i = 0; i < 20; i++) {
        CAPTURE(i);
        auto seen = std::make_shared<Seen>(); // Every callback holds a reference.
        auto client = std::make_unique<MoonrakerClient>();

        client->set_state_change_callback([seen](ConnectionState, ConnectionState) {
            seen->state_changes++;
            throw std::runtime_error("state");
        });
        client->register_notify_update([seen](const json&) { throw std::runtime_error("notify"); });
        client->register_method_callback(
            "test_method", "handler", [seen](const json&) { throw std::runtime_error("method"); });
        REQUIRE_NOTHROW(client->connect(
            "ws://127.0.0.1:19999/websocket",
            [seen]() {
                seen->opened = true;
                throw std::runtime_error("onopen");
            },
            [seen]() { throw std::runtime_error("onclose"); }));

        // Refused inline while not connected; the error callback sends again from inside.
        REQUIRE_NOTHROW(client->send_jsonrpc(
            "printer.info", json(), [seen](json) { throw std::runtime_error("success"); },
            [seen, raw = client.get()](const MoonrakerError&) {
                seen->refused++;
                raw->send_jsonrpc(
                    "server.info", json(), [](json) {},
                    [seen](const MoonrakerError&) { seen->refused++; });
                throw std::runtime_error("error");
            }));
        CHECK(seen->refused == 2);
        CHECK(seen->state_changes >= 1); // CONNECTING

        REQUIRE_NOTHROW(client.reset());

        CHECK(seen.use_count() == 1);
        changes_at_destroy.push_back(seen->state_changes);
        all.push_back(std::move(seen));
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    for (size_t i = 0; i < all.size(); ++i) {
        CAPTURE(i);
        CHECK_FALSE(all[i]->opened);
        CHECK(all[i]->state_changes == changes_at_destroy[i]);
    }
}

TEST_CASE("MoonrakerClient state change callback is exception safe",
          "[connection][security][exception][issue9][eventloop][slow]") {
    auto client = std::make_unique<MoonrakerClient>();

    SECTION("State change callback that throws doesn't crash") {
        // The refused connect's onclose changes state on the loop thread, possibly after
        // the body returns, while the client still holds this callback.
        auto callback_invoked = std::make_shared<std::atomic<bool>>(false);

        client->set_state_change_callback(
            [callback_invoked](ConnectionState old_state, ConnectionState new_state) {
                *callback_invoked = true;
                throw std::runtime_error("Test exception in state callback");
            });

        // Trigger state change by attempting connection
        // Exception should be caught and logged, not propagate
        REQUIRE_NOTHROW(client->connect("ws://127.0.0.1:19999/websocket", []() {}, []() {}));

        REQUIRE(callback_invoked->load());
    }
}
