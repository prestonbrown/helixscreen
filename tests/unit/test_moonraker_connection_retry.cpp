// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_client.h"
#include "hv/EventLoopThread.h"

#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace std::chrono;

// An address in RFC 5737 TEST-NET-1 never answers, so every attempt runs to the
// configured timeout.

static constexpr uint32_t kTestTimeoutMs = 1000; // 1 second for fast tests
static constexpr const char* INVALID_URL = "ws://192.0.2.1:7125/websocket";

class MoonrakerConnectionRetryFixture {
  public:
    MoonrakerConnectionRetryFixture() {
        loop_thread_ = std::make_shared<hv::EventLoopThread>();
        loop_thread_->start();

        client_ = std::make_unique<MoonrakerClient>(loop_thread_->loop());

        client_->set_connection_timeout(kTestTimeoutMs);
        client_->set_default_request_timeout(kTestTimeoutMs);

        client_->setReconnect(nullptr);
    }

    ~MoonrakerConnectionRetryFixture() {
        // disconnect() posts a close event to the libhv loop. The Channel
        // must remain alive until either the event is dispatched or the
        // loop is stopped — deleting client_ first races with the loop
        // thread running Channel::close() on freed memory (a heap-use-after-free).
        if (client_) {
            client_->disconnect();
        }
        loop_thread_->stop(true);
        client_.reset();
    }

    std::shared_ptr<hv::EventLoopThread> loop_thread_;
    std::unique_ptr<MoonrakerClient> client_;
};

TEST_CASE("Moonraker connection retries work correctly", "[connection][eventloop][slow]") {
    // Declared before the fixture: its destructor pumps the loop, which can still
    // dispatch a disconnect callback that reads all of these.
    std::atomic<bool> connected{false};
    std::atomic<bool> all_done{false};
    std::atomic<int> attempt{0};
    std::mutex mutex;
    std::vector<ConnectionState> states;
    std::vector<milliseconds> durations;
    std::function<void()> do_attempt;
    MoonrakerConnectionRetryFixture fixture;

    fixture.client_->set_state_change_callback([&](ConnectionState, ConnectionState new_state) {
        std::lock_guard<std::mutex> lock(mutex);
        states.push_back(new_state);
    });

    // The second attempt is made from inside the first one's disconnect callback.
    do_attempt = [&]() {
        int current_attempt = ++attempt;
        auto start = steady_clock::now();
        fixture.client_->connect(
            INVALID_URL, [&]() { connected = true; },
            [&, start, current_attempt]() {
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    durations.push_back(duration_cast<milliseconds>(steady_clock::now() - start));
                }
                if (current_attempt < 2) {
                    do_attempt();
                } else {
                    all_done = true;
                }
            });
    };
    do_attempt();

    for (int i = 0; i < 50 && !all_done; i++) {
        std::this_thread::sleep_for(milliseconds(100));
    }

    {
        std::lock_guard<std::mutex> lock(mutex);
        REQUIRE(durations.size() == 2);
        for (const auto& duration : durations) {
            CHECK(duration.count() >= kTestTimeoutMs - 500);
            CHECK(duration.count() < kTestTimeoutMs * 2);
        }
        REQUIRE(states.size() >= 4);
        CHECK(states[0] == ConnectionState::CONNECTING);
        CHECK(states[1] == ConnectionState::DISCONNECTED);
        CHECK(states[2] == ConnectionState::CONNECTING);
        CHECK(states[3] == ConnectionState::DISCONNECTED);
    }

    // A disconnect in the middle of an attempt
    fixture.client_->connect(INVALID_URL, [&]() { connected = true; }, []() {});
    std::this_thread::sleep_for(milliseconds(200));
    fixture.client_->disconnect();
    std::this_thread::sleep_for(milliseconds(300));

    CHECK_FALSE(connected);
    CHECK(fixture.client_->get_connection_state() == ConnectionState::DISCONNECTED);
}
