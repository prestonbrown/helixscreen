// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_motion.h"

#if HELIX_ENABLE_SCREENSAVER
#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_test_access.h"
#endif

#include <cmath>
#include <cstdint>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::screensaver;

// MotionClock

TEST_CASE("MotionClock reports the time between calls, across the wrap, clamped and reset",
          "[screensaver_motion]") {
    MotionClock clock;
    clock.reset(1000);
    CHECK(clock.advance(1033) == 33);
    CHECK(clock.advance(1050) == 17);
    CHECK(clock.advance(1050) == 0);

    // 10 ms up to UINT32_MAX, 1 ms to wrap to 0, 20 ms more.
    clock.reset(UINT32_MAX - 10);
    CHECK(clock.advance(20) == 31);

    clock.reset(0);
    CHECK(clock.advance(MotionClock::kMaxGapMs) == MotionClock::kMaxGapMs);
    CHECK(clock.advance(MotionClock::kMaxGapMs + 60000) == MotionClock::kMaxGapMs);
    // The clamp spends the whole gap: the next call measures from the late call.
    CHECK(clock.advance(MotionClock::kMaxGapMs + 60010) == 10);
}

// flight_pos_at

TEST_CASE("flight_pos_at flies left and down after its delay, over and over",
          "[screensaver_motion]") {
    struct Row {
        const char* name;
        uint32_t t_ms;
        int32_t x0, y0, flight_ms, delay_ms;
        bool started;
        int32_t x, y;
    };
    const Row rows[] = {
        {"in the delay", 4999, 700, -80, 10000, 5000, false, 700, -80},
        {"as the delay ends", 5000, 700, -80, 10000, 5000, true, 700, -80},
        {"a quarter flown", 2500, 700, -80, 10000, 0, true, 300, 320},
        // 110 ms into a 24 s flight: 1600 * 110 / 24000 = 7.33, truncated.
        {"measured from the delay", 12110, 10, 20, 24000, 12000, true, 3, 27},
        {"the next flight", 11000, 700, -80, 10000, 1000, true, 700, -80},
        {"three flights later", 32000, 700, -80, 10000, 1000, true, 540, 80},
        {"last ms of a long one", 23999, 0, 0, 24000, 0, true, -1599, 1599},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const FlightPos pos =
            flight_pos_at(row.t_ms, row.x0, row.y0, row.flight_ms, row.delay_ms, 1600);
        CHECK(pos.started == row.started);
        CHECK(pos.x == row.x);
        CHECK(pos.y == row.y);
    }
}

TEST_CASE("flap_frame_at ping-pongs the wing frames from its initial one after the delay",
          "[screensaver_motion]") {
    struct Row {
        uint32_t t_ms;
        int32_t delay_ms;
        uint8_t initial;
        int frame;
    };
    const Row rows[] = {
        // Steps of 100 ms from frame 0: each held a whole step, up and back down.
        {0, 0, 0, 0},
        {99, 0, 0, 0},
        {100, 0, 0, 1},
        {200, 0, 0, 2},
        {300, 0, 0, 3},
        {400, 0, 0, 2},
        {500, 0, 0, 1},
        {600, 0, 0, 0},
        {700, 0, 0, 1},
        // A reversed toaster starts part way up.
        {0, 0, 2, 2},
        {100, 0, 2, 3},
        {200, 0, 2, 2},
        // The initial frame shows until the delay ends.
        {0, 4000, 2, 2},
        {3999, 4000, 2, 2},
        {4100, 4000, 2, 3},
    };
    for (const Row& row : rows) {
        CAPTURE(row.t_ms, row.delay_ms, static_cast<int>(row.initial));
        CHECK(flap_frame_at(row.t_ms, row.delay_ms, 100, row.initial) == row.frame);
    }
}

// StepAccumulator

TEST_CASE("StepAccumulator carries part steps, caps a call and drops what is past the cap",
          "[screensaver_motion]") {
    StepAccumulator acc;
    CHECK(acc.steps_due(60, 100, 3) == 0);
    CHECK(acc.steps_due(60, 100, 3) == 1); // 120: one step, 20 carried
    CHECK(acc.steps_due(79, 100, 3) == 0);
    CHECK(acc.steps_due(1, 100, 3) == 1);
    // 4 steps due and 50 ms over: the fourth is dropped, the partial step is not.
    CHECK(acc.steps_due(450, 100, 3) == 3);
    CHECK(acc.steps_due(0, 100, 3) == 0);
    CHECK(acc.steps_due(50, 100, 3) == 1);
    // reset() drops the partial step.
    CHECK(acc.steps_due(90, 100, 3) == 0);
    acc.reset();
    CHECK(acc.steps_due(90, 100, 3) == 0);
    CHECK(acc.steps_due(10, 100, 3) == 1);
}

TEST_CASE("wrap_index folds any integer into [0, n)", "[screensaver_motion]") {
    helix::test::SampleChecks samples;
    for (const int32_t n : {1, 7, 60, 86400}) {
        INFO("n " << n);
        for (int64_t x = -3 * static_cast<int64_t>(n) - 5; x <= 3 * static_cast<int64_t>(n) + 5;
             x += (n > 100 ? 37 : 1)) {
            const auto expect = static_cast<int32_t>(((x % n) + n) % n);
            SAMPLE_REQUIRE(samples, wrap_index(x, n) == expect, x);
            SAMPLE_REQUIRE(samples, wrap_index(x, n) >= 0, x);
            SAMPLE_REQUIRE(samples, wrap_index(x, n) < n, x);
        }
    }
    samples.done((17 + 53 + 371 + 14012) * 3);
    CHECK(wrap_index(-1, 86400) == 86399);
    CHECK(wrap_index(86400, 86400) == 0);
}

#if HELIX_ENABLE_SCREENSAVER

// Starfield and pipes run on frame time

namespace {

using StarAccess = StarfieldScreensaverTestAccess;
using PipesAccess = PipesScreensaverTestAccess;

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "StarfieldScreensaver restarts its seed and clock on start after stop",
                 "[screensaver][screensaver_motion]") {
    StarfieldScreensaver ss;
    ScreensaverStopOnExit<StarfieldScreensaver> stop_on_exit{ss};
    SaverTestAccess::set_fixed_seed(ss, 4321);

    ss.start();
    REQUIRE(ss.is_active());
    const auto at_start = StarAccess::stars(ss);
    advance_saver(ss, 66);
    const auto first_frame = StarAccess::stars(ss);

    int moved = 0;
    for (size_t i = 0; i < at_start.size(); i++) {
        // A recycled star has a new random position.
        if (!screensaver_same_bits(first_frame[i].x, at_start[i].x)) {
            continue;
        }
        CAPTURE(i);
        CHECK(first_frame[i].z == Catch::Approx(at_start[i].z - at_start[i].speed * 2.0f));
        moved++;
    }
    REQUIRE(moved > 0);

    ss.stop();
    lv_tick_inc(5000);
    ss.start();
    REQUIRE(ss.is_active());
    CHECK(StarAccess::stars(ss) == at_start);

    advance_saver(ss, 66);
    CHECK(StarAccess::stars(ss) == first_frame);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PipesScreensaver grows one step per 100 ms of frame time, capped per callback",
                 "[screensaver][screensaver_motion]") {
    PipesScreensaver one_call;
    ScreensaverStopOnExit<PipesScreensaver> stop_one{one_call};
    PipesScreensaver per_step;
    ScreensaverStopOnExit<PipesScreensaver> stop_per_step{per_step};
    SaverTestAccess::set_fixed_seed(one_call, 77);
    SaverTestAccess::set_fixed_seed(per_step, 77);

    one_call.start();
    per_step.start();
    REQUIRE(one_call.is_active());
    REQUIRE(per_step.is_active());
    REQUIRE(PipesAccess::same_scene(one_call, per_step));

    for (int i = 0; i < 3; i++) {
        advance_saver(per_step, 100);
    }
    // A 450 ms gap: four steps are due, three are drawn.
    lv_tick_inc(150);
    fire_timer(SaverTestAccess::timer(one_call));
    CHECK(PipesAccess::pipes(one_call)[0].segment_count == 3);
    CHECK(PipesAccess::same_scene(one_call, per_step));

    // The fourth is dropped rather than owed to the next callback.
    fire_timer(SaverTestAccess::timer(one_call));
    CHECK(PipesAccess::pipes(one_call)[0].segment_count == 3);
    // The 50 ms left over still counts toward the next step.
    advance_saver(one_call, 50);
    CHECK(PipesAccess::pipes(one_call)[0].segment_count == 4);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "PipesScreensaver restarts its seed and step clock on start after stop",
                 "[screensaver][screensaver_motion]") {
    PipesScreensaver ss;
    ScreensaverStopOnExit<PipesScreensaver> stop_on_exit{ss};
    SaverTestAccess::set_fixed_seed(ss, 3);

    ss.start();
    REQUIRE(ss.is_active());
    const auto at_start = PipesAccess::pipes(ss);
    advance_saver(ss, 250);
    REQUIRE(PipesAccess::pipes(ss)[0].segment_count == 2);

    ss.stop();
    lv_tick_inc(5000);
    ss.start();
    REQUIRE(ss.is_active());
    // The seed replays the starting pipe.
    CHECK(PipesAccess::pipes(ss)[0] == at_start[0]);

    // Neither the 50 ms left from the first run nor the time spent stopped counts.
    advance_saver(ss, 60);
    CHECK(PipesAccess::pipes(ss)[0].segment_count == 0);
    advance_saver(ss, 40);
    CHECK(PipesAccess::pipes(ss)[0].segment_count == 1);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "a pipes level request changes the period at once and the scale at the next screen",
    "[screensaver][screensaver_motion]") {
    PipesScreensaver ss;
    ScreensaverStopOnExit<PipesScreensaver> stop_on_exit{ss};
    SaverTestAccess::set_fixed_seed(ss, 9);
    ss.start();
    REQUIRE(ss.is_active());
    REQUIRE(PipesAccess::sim(ss).renderer().scale() == 1);

    ss.request_level(2);
    CHECK(ss.level() == 2);
    CHECK(SaverTestAccess::timer(ss)->period == 100);
    CHECK(PipesAccess::sim(ss).renderer().scale() == 1);

    // Run the screen out and through its dissolve; the next screen draws at half resolution.
    const uint32_t first = PipesAccess::sim(ss).screens_started();
    helix::test::SampleChecks samples;
    size_t frames = 0;
    for (int i = 0; i < 20000 && PipesAccess::sim(ss).screens_started() == first; i++) {
        frames++;
        SAMPLE_REQUIRE(samples, PipesAccess::sim(ss).renderer().scale() == 1, i);
        advance_saver(ss, 300);
    }
    samples.done(frames);
    REQUIRE(PipesAccess::sim(ss).screens_started() == first + 1);
    CHECK(PipesAccess::sim(ss).renderer().scale() == 2);
}

#endif // HELIX_ENABLE_SCREENSAVER
