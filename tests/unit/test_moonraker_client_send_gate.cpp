// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_client_send_gate.cpp
 * @brief Tests for the connection_state_ send gate (#909).
 *
 * Context: libhv's WebSocketClient::send() only checks `channel != NULL`,
 * not the WS protocol state. A send issued while the client is CONNECTING /
 * RECONNECTING / DISCONNECTED writes WS frame bytes onto a stream that's not
 * in WS-frame phase — Moonraker silently drops the malformed bytes and the
 * request stalls indefinitely. MoonrakerClient::ready_to_send() guards
 * against this by refusing to send unless connection_state_ == CONNECTED;
 * the 5-arg send_jsonrpc invokes the error callback synchronously with
 * CONNECTION_LOST so callers (panels with in_flight flags, etc.) see
 * immediate failure instead of a stuck request.
 */

#include "../../include/moonraker_client.h"
#include "../../include/moonraker_error.h"
#include "hv/EventLoopThread.h"

#include <atomic>
#include <stdexcept>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Minimal client wrapper — owns an event loop thread so the WS client base
/// is happy, but never connects. connection_state_ stays DISCONNECTED.
struct UnconnectedClient {
    UnconnectedClient() : loop_(std::make_shared<hv::EventLoopThread>()) {
        loop_->start();
        client_ = std::make_unique<MoonrakerClient>(loop_->loop());
    }
    ~UnconnectedClient() {
        // JOIN the loop thread BEFORE destroying the client. With an external loop
        // is_loop_owner is false, so ~WebSocketClient's stop() skips the join and
        // the client's std::function members would be freed under a live thread
        // (#1146).
        loop_->stop();
        loop_->join();
        client_.reset();
    }

    std::shared_ptr<hv::EventLoopThread> loop_;
    std::unique_ptr<MoonrakerClient> client_;
};

} // namespace

TEST_CASE("every send_jsonrpc overload refuses when not connected",
          "[moonraker][client][regression][eventloop][slow]") {
    std::vector<MoonrakerError> errors;
    UnconnectedClient u;
    auto must_not_run = [](const json&) { FAIL("Nothing was sent"); };

    CHECK(u.client_->send_jsonrpc("printer.info") < 0);
    CHECK(u.client_->send_jsonrpc("printer.objects.query",
                                  json{{"objects", {{"toolhead", nullptr}}}}) < 0);
    CHECK(u.client_->send_jsonrpc("printer.info", json(), must_not_run) == kInvalidRequestId);
    REQUIRE(errors.empty());

    CHECK(u.client_->send_jsonrpc("server.files.get_directory", json{{"path", "gcodes"}},
                                  must_not_run, [&errors](const MoonrakerError& err) {
                                      errors.push_back(err);
                                  }) == kInvalidRequestId);
    REQUIRE(errors.size() == 1);
    CHECK(errors[0].method == "server.files.get_directory");
    CHECK(errors[0].type == MoonrakerErrorType::CONNECTION_LOST);
}

TEST_CASE("a throwing error callback at the send gate does not escape send_jsonrpc",
          "[connection][edge][lifecycle][priority5][eventloop][slow]") {
    UnconnectedClient u;
    int thrown = 0;

    // Each refused send invokes its error callback inline; a throw from it must
    // be absorbed so the caller's next send still runs and is refused the same way.
    for (int i = 0; i < 5; i++) {
        REQUIRE_NOTHROW(u.client_->send_jsonrpc(
            "printer.info", json(), [](json) {},
            [&thrown](const MoonrakerError& err) {
                CHECK(err.type == MoonrakerErrorType::CONNECTION_LOST);
                thrown++;
                throw std::runtime_error("Test exception " + std::to_string(thrown));
            }));
    }

    CHECK(thrown == 5);
}
