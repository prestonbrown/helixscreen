// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_callback_helpers.h"

#include "../../include/callback_drain.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"

#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <thread>

#include "../catch_amalgamated.hpp"

// Tests for the bounded in-flight-callback drain barrier.
//
// MoonrakerClient::disconnect() has to wait for callbacks that are mid-flight
// on the libhv event-loop thread before it tears down the connection. Those
// callbacks hold a shared lock; the drain takes the exclusive one.
//
// The wait MUST be bounded. disconnect() runs on the UI thread (the display
// wake path reaches it via force_reconnect), so an unbounded acquire turns one
// wedged callback into a permanently frozen touchscreen, the whole app parked
// in pthread_rwlock_wrlock with the main loop never ticking again.

using namespace std::chrono_literals;

TEST_CASE("drain_shared_holders gives up instead of hanging on a wedged callback",
          "[connection][drain]") {
    std::shared_mutex m;
    std::atomic<bool> release{false};
    std::atomic<bool> holding{false};

    // Stand in for a callback that took the shared lock and never finished.
    std::thread wedged([&] {
        std::shared_lock<std::shared_mutex> lk(m);
        holding.store(true);
        while (!release.load()) {
            std::this_thread::sleep_for(5ms);
        }
    });

    while (!holding.load()) {
        std::this_thread::sleep_for(1ms);
    }

    auto start = std::chrono::steady_clock::now();
    bool drained = helix::drain_shared_holders(m, 300ms);
    auto elapsed = std::chrono::steady_clock::now() - start;

    // The point of the whole exercise: it came back, and it reported failure
    // rather than pretending the callbacks had drained.
    REQUIRE_FALSE(drained);
    REQUIRE(elapsed >= 250ms); // actually waited
    REQUIRE(elapsed < 5000ms); // but did not hang

    release.store(true);
    wedged.join();
}

TEST_CASE("drain_shared_holders succeeds once the in-flight callback finishes",
          "[connection][drain]") {
    std::shared_mutex m;
    std::atomic<bool> holding{false};

    // A callback that is slow but not wedged, the drain must wait for it and
    // then succeed, not time out early.
    std::thread slow([&] {
        std::shared_lock<std::shared_mutex> lk(m);
        holding.store(true);
        std::this_thread::sleep_for(200ms);
    });

    while (!holding.load()) {
        std::this_thread::sleep_for(1ms);
    }

    REQUIRE(helix::drain_shared_holders(m, 5000ms));
    slow.join();
}

// Table lambdas: the exception guard and the event readers

TEST_CASE_METHOD(LVGLTestFixture, "a throwing lambda entry logs its callback name and returns",
                 "[callback_helpers]") {
    register_xml_callbacks({
        {"test_cb_throwing_entry",
         [](lv_event_t*) { throw std::runtime_error("boom from the handler"); }},
    });
    lv_obj_t* btn = lv_obj_create(test_screen());
    lv_obj_add_event_cb(btn, lv_xml_get_event_cb(nullptr, "test_cb_throwing_entry"),
                        LV_EVENT_CLICKED, nullptr);

    helix::LogCapture log;
    REQUIRE_NOTHROW(lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr));
    CHECK(log.has_line_with({"test_cb_throwing_entry", "boom from the handler"}));
}
