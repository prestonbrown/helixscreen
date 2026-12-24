// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_starfield_sim.h"

#include <random>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::DirtyRect;
using helix::ui::StarfieldSim;
using StarAccess = StarfieldScreensaverTestAccess;

namespace {

/// A reading with no print: the sky as it flies between prints.
const helix::ui::ClockReading kNoPrint{};

constexpr uint32_t kFrameW = 320;
constexpr uint32_t kFrameH = 200;

/// A frame painted opaque black, as the canvas hands one to a saver.
struct Frame : helix::test::TestFrame {
    Frame() : TestFrame(kFrameW, kFrameH, helix::ui::PixelFormat::XRGB8888) {
        helix::ui::PixelWriter(target).fill(helix::ui::Rgb{0, 0, 0});
    }
};

} // namespace

// StarfieldSim: one frame of stars

TEST_CASE("init places a full population whatever count the last run flew",
          "[screensaver][starfield_sim]") {
    std::minstd_rand rng(11);
    StarfieldSim sim;
    Frame frame;
    sim.init(frame.target, rng, 0, kNoPrint);
    sim.set_active_count(32);
    REQUIRE(sim.active_count() == 32);

    // A saver re-initialises on every start, and the level it last ran at must not
    // survive into the new run.
    sim.init(frame.target, rng, 0, kNoPrint);
    CHECK(sim.active_count() == StarfieldSim::kNumStars);

    std::vector<DirtyRect> dirty;
    sim.step(33, frame.target, rng, kNoPrint, dirty);
    CHECK(dirty.size() > 32);
}

// StarfieldSim: the planet a print approaches

namespace {

using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::StarfieldPlanet;

/// A sky at kFrameW x kFrameH, started on `reading`, that steps 33 ms frames on `reading`.
struct Sky {
    explicit Sky(const ClockReading& start, uint32_t seed = 41) : rng(seed), reading(start) {
        sim.init(frame.target, rng, 0, reading);
    }
    void step(uint32_t dt_ms = 33) {
        sim.step(dt_ms, frame.target, rng, reading, dirty);
    }
    /// Steps `ms` of flight, checking every frame's dirty boxes cover what it changed.
    void fly(uint32_t ms) {
        for (uint32_t t = 0; t < ms; t += 33) {
            const std::vector<uint8_t> before = frame.snapshot();
            step();
            uncovered += helix::test::diff_against(before, frame, dirty).uncovered;
        }
    }
    std::minstd_rand rng;
    StarfieldSim sim;
    Frame frame;
    ClockReading reading;
    std::vector<DirtyRect> dirty;
    size_t uncovered = 0;
};

ClockReading print_at(ClockMode mode, int32_t pct) {
    return helix::test::print_reading_for(mode, pct);
}

} // namespace

TEST_CASE("a failed print's planet shrinks and drifts away", "[screensaver][starfield_sim]") {
    const ClockMode mode = GENERATE(ClockMode::FAILED, ClockMode::CANCELLED);
    CAPTURE(static_cast<int>(mode));
    SECTION("over six seconds") {
        Sky sky(print_at(ClockMode::COUNTDOWN, 50));
        sky.step();
        const StarfieldPlanet from = sky.sim.planet();
        sky.reading = print_at(mode, 50);
        sky.fly(3000);
        CHECK(sky.sim.planet().r < from.r);
        CHECK(sky.sim.planet().r > 0);
        CHECK(sky.sim.planet().cx != from.cx);
        sky.fly(3200);
        CHECK(sky.sim.planet().r == 0);
        CHECK(sky.uncovered == 0);
        // Only stars are left: a sliver of the frame.
        CHECK(helix::test::lit_pixels(sky.frame.target) < kFrameW * kFrameH / 50);
    }
    SECTION("a sky started after the print failed shows no planet") {
        Sky sky(print_at(mode, 50));
        sky.fly(1000);
        CHECK(sky.sim.planet().r == 0);
    }
}

// StarfieldScreensaver: stepping and invalidating in the timer callback

TEST_CASE_METHOD(LVGLTestFixture,
                 "a starfield level thins the stars and the areas a frame invalidates",
                 "[screensaver][starfield_sim]") {
    StarfieldScreensaver ss;
    ScreensaverStopOnExit<StarfieldScreensaver> stop_on_exit{ss};
    ss.start();
    REQUIRE(ss.is_active());
    REQUIRE(ss.level_count() == 4);
    REQUIRE(StarAccess::active_star_count(ss) == 150);
    lv_obj_t* canvas_obj = SaverTestAccess::canvas(ss);
    // Invalidations are clipped to the object's coords, which a layout pass computes.
    lv_obj_update_layout(canvas_obj);
    helix::test::InvalidatedAreas invalidated(lv_obj_get_display(canvas_obj));

    // Stars drawn on frame at a fixed depth, so a frame's area count is its star count.
    StarAccess::place_stars(ss, 0.02f, -0.02f, 0.9f);
    const auto step_frame = [&]() {
        invalidated.areas.clear();
        advance_saver(ss, 33);
    };

    step_frame();
    // One area per star, never the single spanning box a scattered sky would force.
    CHECK(invalidated.areas.size() == 150);
    CHECK(invalidated.areas.size() <= helix::ui::kSaverMaxDirtyAreas);

    const int level_stars[] = {150, 96, 64, 32};
    for (size_t level = 1; level < ss.level_count(); level++) {
        CAPTURE(level);
        ss.request_level(level);
        CHECK(StarAccess::active_star_count(ss) == level_stars[level]);
        step_frame(); // the stars the rung parks erase here
        step_frame();
        CHECK(invalidated.areas.size() == static_cast<size_t>(level_stars[level]));
        CHECK(invalidated.areas.size() <= helix::ui::kSaverMaxDirtyAreas);
    }
    CHECK(ss.level() == 3);
}

#endif // HELIX_ENABLE_SCREENSAVER
