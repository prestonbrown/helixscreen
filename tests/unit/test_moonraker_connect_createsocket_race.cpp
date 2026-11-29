// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../mocks/mock_websocket_server.h"
#include "hv/EventLoopThread.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono;

namespace {

// Callback counters live on the heap: the fixture destructor's disconnect()
// fires one last on_ws_close on the loop thread, after the test body's locals
// are gone.
struct StormCounters {
    std::atomic<int> connected{0};
    std::atomic<int> disconnected{0};
};

// The retry delay sits at its floor so the loop thread is dialing from libhv's
// reconnect timer almost back to back while the main thread calls connect().
constexpr uint32_t kReconnectMinDelayMs = 1;
constexpr uint32_t kReconnectMaxDelayMs = 2;
constexpr uint32_t kConnectTimeoutMs = 200;
constexpr int kStormIterations = 300;
// Space between calls: long enough for the loop to dial, get refused and close the
// channel, so the next connect() finds the channel closed and leaves the retry chain
// armed; short enough that the main thread is inside connect() when the timer fires.
constexpr int kConnectSpacingUs = 250;
// Every round that is a force_reconnect(): it is disconnect() + connect(), and
// disconnect() clears the chain, so it cannot be every round.
constexpr int kForceReconnectEvery = 32;

// A loopback port with no listener: every dial is refused at once.
int port_with_no_listener() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    int port = -1;
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), len) == 0 &&
        ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0) {
        port = ntohs(addr.sin_port);
    }
    ::close(fd);
    return port;
}

} // namespace

/**
 * MoonrakerClient::connect() and force_reconnect() run on the caller's thread
 * while libhv's loop thread is running and handling events. This fixture keeps
 * a real loop busy (a refused port so the retry timer cycles, or a live mock
 * server so handshakes complete) and drives both entry points from the test
 * thread, which is never the loop thread.
 */
class ConnectStormFixture : public LVGLTestFixture {
  public:
    ConnectStormFixture() {
        loop_thread_ = std::make_shared<hv::EventLoopThread>();
        loop_thread_->start();
        client_ = std::make_unique<MoonrakerClient>(loop_thread_->loop());
        client_->configure_timeouts(kConnectTimeoutMs, 1000, 1000, kReconnectMinDelayMs,
                                    kReconnectMaxDelayMs);
        counters_ = std::make_shared<StormCounters>();
    }

    ~ConnectStormFixture() override {
        // Drain the callbacks, then let the loop thread run everything the storm
        // queued before it is stopped: a loop being joined still drains its queue,
        // and a post made during that drain reads the loop pointer while stop()
        // clears it on this thread. The sentinel runs after every earlier post;
        // the retry and health timers were killed ahead of it. Then join, and only
        // then free the client and the server.
        if (client_) {
            client_->disconnect();
        }
        auto drained = std::make_shared<std::atomic<bool>>(false);
        loop_thread_->loop()->runInLoop([drained]() { drained->store(true); });
        const auto deadline = steady_clock::now() + seconds(5);
        while (!drained->load() && steady_clock::now() < deadline) {
            std::this_thread::sleep_for(milliseconds(1));
        }
        loop_thread_->stop(true);
        client_.reset();
        if (server_) {
            server_->stop();
        }
    }

    SharedCallback<void()> on_connected() {
        return [c = counters_]() { ++c->connected; };
    }

    SharedCallback<void()> on_disconnected() {
        return [c = counters_]() { ++c->disconnected; };
    }

    // The storm: connect() from this thread, and force_reconnect() every
    // kForceReconnectEvery rounds, while the loop thread handles what each of
    // them starts.
    void storm(const std::string& url, int iterations) {
        for (int i = 0; i < iterations; ++i) {
            client_->connect(url.c_str(), on_connected(), on_disconnected());
            if (i % kForceReconnectEvery == kForceReconnectEvery - 1) {
                client_->force_reconnect();
            }
            std::this_thread::sleep_for(microseconds(kConnectSpacingUs));
        }
    }

    std::shared_ptr<hv::EventLoopThread> loop_thread_;
    std::unique_ptr<MoonrakerClient> client_;
    std::unique_ptr<MockWebSocketServer> server_;
    std::shared_ptr<StormCounters> counters_;
};

TEST_CASE_METHOD(ConnectStormFixture,
                 "connect() and force_reconnect() from the main thread stay ordered against a "
                 "running loop",
                 "[connection][eventloop][threading][1293][slow]") {
    SECTION("against a refused port, the retry timer dials from the loop thread") {
        const int dead_port = port_with_no_listener();
        REQUIRE(dead_port > 0);
        const std::string dead_url = "ws://127.0.0.1:" + std::to_string(dead_port) + "/websocket";

        // The first dial arms libhv's own retry chain: every refused attempt
        // re-arms the timer, and the timer runs startConnect() on the loop
        // thread while the storm below calls connect() from this one.
        REQUIRE(client_->connect(dead_url.c_str(), on_connected(), on_disconnected()) == 0);

        storm(dead_url, kStormIterations);

        // The setup reached the branch: the loop thread dialed on its own, and
        // nothing ever connected.
        CHECK(counters_->disconnected.load() > 0);
        CHECK(counters_->connected.load() == 0);
        CHECK(client_->get_connection_state() != ConnectionState::CONNECTED);
    }

    SECTION("against a live server, handshakes complete on the loop thread mid-storm") {
        server_ = std::make_unique<MockWebSocketServer>();
        server_->on_method("printer.info", [](const json&) {
            return json{{"state", "ready"}, {"hostname", "storm-printer"}};
        });
        REQUIRE(server_->start(0) > 0);
        const std::string live_url = server_->url();

        storm(live_url, kStormIterations);

        // The setup reached the branch: upgrades completed on the loop thread
        // in the middle of the storm.
        CHECK(counters_->connected.load() > 0);

        // The ordering protects this: after the storm one clean connect()
        // reaches the server, and exactly one session is live. A dial the
        // storm left behind would show up as a second connection.
        auto connected_again = std::make_shared<std::atomic<bool>>(false);
        REQUIRE(client_->connect(
                    live_url.c_str(), [connected_again]() { connected_again->store(true); },
                    on_disconnected()) == 0);
        const bool settled = wait_until(
            [&] {
                return connected_again->load() && server_->connection_count() == 1 &&
                       client_->get_connection_state() == ConnectionState::CONNECTED;
            },
            10000);
        CHECK(settled);
        CHECK(server_->connection_count() == 1);
        CHECK(client_->get_connection_state() == ConnectionState::CONNECTED);
    }
}
