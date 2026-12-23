// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/main_loop_heartbeat.h"
#include "../lvgl_test_fixture.h"
#include "core/subject.h"
#include "in_flight_guard.h"
#include "main_loop_handler.h"
#include "system/lvgl_thread_check.h"

#include <chrono>
#include <cstdint>
#include <thread>

#include "../catch_amalgamated.hpp"

// Main-loop liveness. A deadlocked UI thread is invisible to the watchdog, so only the LVGL loop
// can prove it is alive. Time is a parameter of the detector: nothing here sleeps.

using helix::MainLoopHangDetector;
using helix::MainLoopHeartbeat;

namespace {
constexpr uint32_t kThresholdMs = 60000;
}

TEST_CASE("MainLoopHeartbeat is unarmed until the loop actually ticks", "[hang][heartbeat]") {
    MainLoopHeartbeat::reset();
    REQUIRE_FALSE(MainLoopHeartbeat::armed());
    REQUIRE(MainLoopHeartbeat::count() == 0);

    MainLoopHeartbeat::beat();

    REQUIRE(MainLoopHeartbeat::armed());
    REQUIRE(MainLoopHeartbeat::count() == 1);
    MainLoopHeartbeat::reset();
}

TEST_CASE("MainLoopHangDetector times a stuck loop from the last hold", "[hang][heartbeat]") {
    MainLoopHangDetector d(kThresholdMs);
    REQUIRE(d.sample(1, 0) == 0);

    // Hidden for ten minutes with the loop parked: no part of it is a stall.
    for (uint64_t t = 5000; t <= 600000; t += 5000) {
        d.hold(1, t);
    }
    CHECK(d.sample(1, 605000) == 0);

    // Shown again and still stuck: reported, timed from when it came back.
    CHECK(d.sample(1, 600000 + kThresholdMs - 1) == 0);
    CHECK(d.sample(1, 600000 + kThresholdMs) == kThresholdMs);

    // A hold after a report re-arms, and the parked time is not a recovered stall.
    d.hold(1, 700000);
    CHECK_FALSE(d.stalled());
    CHECK(d.sample(2, 705000) == 0);
    CHECK(d.recovered_stall_ms() == 0);
}

using namespace helix;
using namespace helix::application;

TEST_CASE("MainLoopHandler: the screenshot fires once, at its delay", "[mainloop][application]") {
    MainLoopHandler handler;
    MainLoopHandler::Config config;
    config.screenshot_enabled = true;
    config.screenshot_delay_ms = 1000;
    handler.init(config, 0);

    handler.on_frame(999);
    CHECK_FALSE(handler.should_take_screenshot());
    handler.on_frame(1000);
    CHECK(handler.should_take_screenshot());
    handler.mark_screenshot_taken();
    handler.on_frame(2000);
    CHECK_FALSE(handler.should_take_screenshot());

    config.screenshot_enabled = false;
    handler.init(config, 0);
    handler.on_frame(5000);
    CHECK_FALSE(handler.should_take_screenshot());
}

TEST_CASE("MainLoopHandler: auto-quit counts from the start, and 0 is off",
          "[mainloop][application]") {
    MainLoopHandler handler;
    MainLoopHandler::Config config;
    config.timeout_sec = 5;
    handler.init(config, 1000);

    handler.on_frame(5999);
    CHECK_FALSE(handler.should_quit());
    handler.on_frame(6000);
    CHECK(handler.should_quit());

    config.timeout_sec = 0;
    handler.init(config, 0);
    handler.on_frame(100000);
    CHECK_FALSE(handler.should_quit());
}

// helix::InFlightGuard (#910). Stuck detection runs on an injected @c now.

using helix::InFlightGuard;
using Result = helix::InFlightGuard::AcquireResult;
using Clock = helix::InFlightGuard::Clock;
using namespace std::chrono_literals;

TEST_CASE("InFlightGuard: stuck request self-heals and re-bases started_at", "[inflight]") {
    InFlightGuard g(30000ms);
    auto t0 = Clock::now();
    REQUIRE(g.try_acquire(false, t0) == Result::Acquired);

    // 31s later the prior response is presumed lost — recover.
    auto t_stuck = t0 + 31s;
    REQUIRE(g.is_stuck(t_stuck) == true);
    REQUIRE(g.try_acquire(false, t_stuck) == Result::RecoveredStuck);
    REQUIRE(g.active() == true);

    // started_at was re-based to t_stuck: not stuck again until another 30s pass.
    REQUIRE(g.is_stuck(t_stuck + 5s) == false);
    REQUIRE(g.try_acquire(false, t_stuck + 5s) == Result::Skipped);
    REQUIRE(g.is_stuck(t_stuck + 30s) == true);
}

TEST_CASE("InFlightGuard: stuck from exactly the threshold, not a millisecond before",
          "[inflight]") {
    InFlightGuard g(30000ms);
    auto t0 = Clock::now();
    REQUIRE(g.try_acquire(false, t0) == Result::Acquired);

    auto almost = t0 + 30s - 1ms;
    REQUIRE(g.is_stuck(almost) == false);
    REQUIRE(g.try_acquire(false, almost) == Result::Skipped);

    REQUIRE(g.is_stuck(t0 + 30s) == true);
    REQUIRE(g.try_acquire(false, t0 + 30s) == Result::RecoveredStuck);
}

using namespace helix::lvgl_thread_check;

namespace {

/// Sets a mode and an empty site set for the scope, then restores the mode.
struct ModeScope {
    explicit ModeScope(Mode m) : saved_(current_mode()) {
        set_mode(m);
        reset_reported_sites();
    }
    ~ModeScope() {
        set_mode(saved_);
        reset_reported_sites();
    }
    Mode saved_;
};

void set_int_off_thread(lv_subject_t* subject, int32_t value) {
    std::thread([subject, value] { lv_subject_set_int(subject, value); }).join();
}

} // namespace

TEST_CASE("lvgl_thread_check parses HELIX_LVGL_THREAD_CHECK values", "[lvgl_thread_check]") {
    CHECK(parse_mode("off", Mode::Report) == Mode::Off);
    CHECK(parse_mode("0", Mode::Report) == Mode::Off);
    CHECK(parse_mode("report", Mode::Off) == Mode::Report);
    CHECK(parse_mode("abort", Mode::Off) == Mode::Abort);
    CHECK(parse_mode(nullptr, Mode::Report) == Mode::Report);
    CHECK(parse_mode("", Mode::Abort) == Mode::Abort);
    CHECK(parse_mode("ABORT", Mode::Report) == Mode::Report);
}

TEST_CASE_METHOD(LVGLTestFixture, "lvgl_thread_check reports each off-thread site once, none off",
                 "[lvgl_thread_check]") {
    helix::Subject subject;
    subject.init_int(0);
    lv_obj_t* obj = lv_obj_create(test_screen());
    {
        ModeScope scope(Mode::Off);
        set_int_off_thread(&subject, 5);
        CHECK(reported_site_count() == 0);
    }

    ModeScope scope(Mode::Report);
    lv_subject_set_int(&subject, 1);
    lv_subject_notify(&subject);
    lv_timer_t* on_thread = lv_timer_create([](lv_timer_t*) {}, 1000, nullptr);
    lv_timer_delete(on_thread);
    CHECK(reported_site_count() == 0);

    for (int i = 0; i < 3; ++i) {
        set_int_off_thread(&subject, 2 + i);
    }
    CHECK(reported_site_count() == 1);

    // Each entry point is a site of its own: notify, timer create and delete, object delete.
    std::thread([&subject] { lv_subject_notify(&subject); }).join();
    CHECK(reported_site_count() == 2);
    std::thread([] {
        lv_timer_t* timer = lv_timer_create([](lv_timer_t*) {}, 1000, nullptr);
        lv_timer_delete(timer);
    }).join();
    CHECK(reported_site_count() == 4);
    std::thread([obj] { lv_obj_delete(obj); }).join();
    CHECK(reported_site_count() == 5);
}
