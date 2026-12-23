// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_starfield_sim.h"

#include <algorithm>
#include <cmath>
#include <random>
#include <utility>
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

/// The planet's radius at `pct` on the test frame: 2% to 22% of its shorter side.
int32_t planet_radius_at(int32_t pct) {
    const float share = 0.02f + 0.20f * static_cast<float>(pct) / 100.0f;
    return static_cast<int32_t>(std::lround(share * static_cast<float>(kFrameH)));
}

} // namespace

/// The radius a finished print's planet arrives at on the test frame.
int32_t done_radius() {
    return static_cast<int32_t>(std::lround(helix::ui::kStarfieldDoneShare *
                                            static_cast<float>(std::min(kFrameW, kFrameH))));
}

TEST_CASE("the planet grows with the print and arrives when it finishes",
          "[screensaver][starfield_sim]") {
    Sky none(kNoPrint);
    none.fly(3000);
    CHECK(none.sim.planet().r == 0);

    Sky sky(print_at(ClockMode::COUNTDOWN, 20));
    sky.step();
    const int32_t from = sky.sim.planet().r;
    CHECK(from == planet_radius_at(20));
    CHECK(sky.sim.planet().cx == static_cast<int32_t>(kFrameW / 2));
    CHECK(sky.sim.planet().cy == static_cast<int32_t>(kFrameH / 2));
    const helix::ui::Rgb centre = sky.frame.at(sky.sim.planet().cx, sky.sim.planet().cy);
    CHECK(std::max({centre.r, centre.g, centre.b}) > 40);

    // It eases to a new size, and once there a frame leaves it alone.
    sky.reading = print_at(ClockMode::COUNTDOWN, 80);
    sky.step();
    CHECK(sky.sim.planet().r > from);
    CHECK(sky.sim.planet().r < planet_radius_at(80));
    sky.fly(6000);
    CHECK(sky.sim.planet().r == planet_radius_at(80));
    const int32_t r = sky.sim.planet().r;
    const DirtyRect disc{sky.sim.planet().cx - r, sky.sim.planet().cy - r, sky.sim.planet().cx + r,
                         sky.sim.planet().cy + r};
    sky.step();
    CHECK(std::none_of(sky.dirty.begin(), sky.dirty.end(),
                       [&disc](const DirtyRect& d) { return d.area() >= disc.area(); }));

    // A paused print slows the stars.
    sky.reading = print_at(ClockMode::PAUSED, 80);
    sky.fly(2000);
    CHECK(sky.sim.speed_scale() == Catch::Approx(0.15f));
    sky.reading = print_at(ClockMode::COUNTDOWN, 80);
    sky.fly(2000);
    CHECK(sky.sim.speed_scale() == 1.0f);

    // Arriving, and a new print shrinking it back, repaint the large disc at most every 100 ms.
    for (const bool arriving : {true, false}) {
        CAPTURE(arriving);
        sky.reading = arriving ? print_at(ClockMode::DONE, 100) : print_at(ClockMode::COUNTDOWN, 0);
        int large_frames = 0;
        int large_repaints = 0;
        for (uint32_t t = 0; t < helix::ui::kStarfieldArriveMs + 400; t += 33) {
            const StarfieldPlanet was = sky.sim.planet();
            sky.fly(33);
            const StarfieldPlanet now = sky.sim.planet();
            const bool large = std::max(now.r, was.r) > planet_radius_at(100);
            large_frames += large ? 1 : 0;
            large_repaints += large && !(now == was) ? 1 : 0;
        }
        CAPTURE(large_frames);
        CHECK(large_repaints <= large_frames * 33 / 100 + 2);
        CHECK(large_repaints >= 3);
        CHECK(sky.sim.planet().r == (arriving ? done_radius() : planet_radius_at(0)));
        if (arriving) {
            // It holds there while the stars keep drifting.
            CHECK(helix::test::lit_pixels(sky.frame.target) <
                  static_cast<size_t>(kFrameW) * kFrameH);
            const StarfieldPlanet arrived = sky.sim.planet();
            const std::vector<uint8_t> before = sky.frame.snapshot();
            sky.fly(3000);
            CHECK(sky.sim.planet() == arrived);
            CHECK(helix::test::bytes_differing(before, sky.frame.bytes) > 0);
        }
    }
    CHECK(sky.uncovered == 0);

    Sky late(print_at(ClockMode::DONE, 100));
    late.step();
    CHECK(late.sim.planet().r == done_radius());
}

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
