// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER
#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_pipes.h"
#endif

#include <cstdint>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::screensaver;

// StepAccumulator

#if HELIX_ENABLE_SCREENSAVER

// Starfield and pipes run on frame time

namespace {

using PipesAccess = PipesScreensaverTestAccess;

} // namespace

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
