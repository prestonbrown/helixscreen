// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_fireworks_sim.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <random>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::count_pixels;
using helix::test::diff_against;
using helix::test::FrameDiff;
using helix::test::print_reading_for;
using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::FireworksPacing;
using helix::ui::FireworksSim;
using helix::ui::kFireworksLevelCount;
using helix::ui::kFireworksLevels;
using helix::ui::PixelFormat;
using helix::ui::Rgb;

namespace {

constexpr uint32_t W = 320;
constexpr uint32_t H = 200;

/// The reading of a frame with no print.
const ClockReading kNoPrint{};

/// A frame of the size every fireworks sim test draws.
struct SimFrame : helix::test::TestFrame {
    explicit SimFrame(PixelFormat format) : TestFrame(W, H, format) {}
};

/// A busy sky: a shell every 150 to 400 ms and a finale every 6 s.
FireworksPacing busy_pacing() {
    FireworksPacing pacing;
    pacing.first_launch_ms = 50;
    pacing.min_gap_ms = 150;
    pacing.max_gap_ms = 400;
    pacing.finale_every_ms = 6000;
    pacing.finale_span_ms = 1500;
    return pacing;
}

uint8_t only(FireworksSim::BurstKind kind) {
    return static_cast<uint8_t>(1u << static_cast<unsigned>(kind));
}

/// Pixels brighter than any sky or star colour: a spark or a rocket.
size_t lit_pixels(const SimFrame& frame) {
    return count_pixels(frame.target, [](Rgb c) { return c.r > 120 || c.g > 120; });
}

} // namespace

// FireworksSim

TEST_CASE("every pixel a fireworks frame changes lies in one of its dirty boxes",
          "[screensaver][fireworks_sim]") {
    using Kind = FireworksSim::BurstKind;
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    const uint8_t kinds = GENERATE(FireworksSim::kAllKinds, only(Kind::PALM), only(Kind::CROSSETTE),
                                   only(Kind::STROBE));
    CAPTURE(static_cast<int>(format), static_cast<int>(kinds));
    std::minstd_rand rng(21);
    FireworksSim sim;
    SimFrame frame(format);
    sim.init(frame.target, rng, 0, busy_pacing());
    sim.set_kinds(kinds);

    std::vector<DirtyRect> dirty;
    size_t changed = 0;
    size_t uncovered = 0;
    size_t most_sparks = 0;
    size_t most_boxes = 0;
    size_t most_lit = 0;
    for (int i = 0; i < 700; i++) {
        const std::vector<uint8_t> before = frame.snapshot();
        sim.step(16, frame.target, rng, kNoPrint, dirty);
        const FrameDiff diff = diff_against(before, frame, dirty);
        changed += diff.changed;
        uncovered += diff.uncovered;
        most_boxes = std::max(most_boxes, dirty.size());
        most_sparks = std::max(most_sparks, sim.sparks_in_use());
        if (i % 50 == 25) {
            most_lit = std::max(most_lit, lit_pixels(frame));
        }
    }
    REQUIRE(changed > 0);
    REQUIRE(most_sparks > 0);
    CHECK(uncovered == 0);
    CHECK(most_boxes > 1);
    CHECK(most_boxes <= 2 * FireworksSim::kMaxBursts);
    CHECK(most_lit > 0);
}

TEST_CASE("burnt-out crossette fragments return to the spark pool",
          "[screensaver][fireworks_sim]") {
    std::minstd_rand rng(31);
    FireworksSim sim;
    SimFrame frame(PixelFormat::XRGB8888);
    sim.init(frame.target, rng, 0, busy_pacing());
    sim.set_kinds(only(FireworksSim::BurstKind::CROSSETTE));

    // Three minutes of shells: far more fragments than the pool holds have lived and died.
    std::vector<DirtyRect> dirty;
    for (uint32_t ms = 0; ms < 180000; ms += 16) {
        sim.step(16, frame.target, rng, kNoPrint, dirty);
    }

    // The shells launched over the next ten seconds still burst.
    size_t most = 0;
    for (uint32_t ms = 0; ms < 10000; ms += 16) {
        sim.step(16, frame.target, rng, kNoPrint, dirty);
        most = std::max(most, sim.sparks_in_use());
    }
    CHECK(most >= kFireworksLevels[0].sparks_per_burst / 8);
}

TEST_CASE("the spark pool is sized at start, never grows, and a full pool drops sparks",
          "[screensaver][fireworks_sim]") {
    std::minstd_rand rng(5);
    FireworksSim sim;
    SimFrame frame(PixelFormat::XRGB8888);

    sim.init(frame.target, rng, 0, busy_pacing());
    CHECK(sim.spark_capacity() == static_cast<size_t>(kFireworksLevels[0].sparks_per_burst) *
                                      kFireworksLevels[0].bursts_at_once);

    // Sized for the cheapest level, then asked for the most expensive: one burst fills the pool.
    const size_t cheapest = kFireworksLevelCount - 1;
    sim.init(frame.target, rng, cheapest, busy_pacing());
    const size_t capacity = sim.spark_capacity();
    REQUIRE(capacity == static_cast<size_t>(kFireworksLevels[cheapest].sparks_per_burst) *
                            kFireworksLevels[cheapest].bursts_at_once);
    sim.request_level(0);

    std::vector<DirtyRect> dirty;
    size_t most = 0;
    size_t capacity_changes = 0;
    for (int i = 0; i < 1200; i++) {
        sim.step(16, frame.target, rng, kNoPrint, dirty);
        capacity_changes += sim.spark_capacity() != capacity ? 1 : 0;
        most = std::max(most, sim.sparks_in_use());
    }
    CHECK(sim.level() == 0);
    CHECK(capacity_changes == 0);
    // Bursts after the pool filled found it full and dropped what did not fit.
    CHECK(most == capacity);
}

// The print

namespace {

/// Steps `sim` in 20 ms frames for `ms` on `print`; the shells launched meanwhile.
uint32_t run_show(FireworksSim& sim, SimFrame& frame, std::minstd_rand& rng,
                  const ClockReading& print, uint32_t ms) {
    const uint32_t before = sim.shells_launched();
    std::vector<DirtyRect> dirty;
    for (uint32_t t = 0; t < ms; t += 20) {
        sim.step(20, frame.target, rng, print, dirty);
    }
    return sim.shells_launched() - before;
}

} // namespace

TEST_CASE("a finished print loops the finale", "[screensaver][fireworks_sim]") {
    std::minstd_rand rng(9);
    FireworksSim sim;
    SimFrame frame(PixelFormat::XRGB8888);
    sim.init(frame.target, rng, kFireworksLevelCount - 1);
    const ClockReading done = print_reading_for(ClockMode::DONE, 100);
    std::vector<DirtyRect> dirty;
    // Every ten seconds of a minute, finale shells are still going up.
    for (int window = 0; window < 6; window++) {
        CAPTURE(window);
        bool finale = false;
        const uint32_t before = sim.shells_launched();
        for (uint32_t t = 0; t < 10000; t += 20) {
            sim.step(20, frame.target, rng, done, dirty);
            finale = finale || sim.finale_running();
        }
        CHECK(finale);
        CHECK(sim.shells_launched() - before >= 3);
    }
    // A new print stops the finale at once.
    for (int i = 0; i < 1000 && !sim.finale_running(); i++) {
        sim.step(20, frame.target, rng, done, dirty);
    }
    REQUIRE(sim.finale_running());
    sim.step(20, frame.target, rng, print_reading_for(ClockMode::PROGRESS, 0), dirty);
    CHECK_FALSE(sim.finale_running());
}

TEST_CASE("a failed print fizzles once in red and goes quiet", "[screensaver][fireworks_sim]") {
    const auto mode = GENERATE(ClockMode::FAILED, ClockMode::CANCELLED);
    CAPTURE(static_cast<int>(mode));
    std::minstd_rand rng(13);
    FireworksSim sim;
    SimFrame frame(PixelFormat::XRGB8888);
    sim.init(frame.target, rng, 0, busy_pacing());
    const ClockReading ended = print_reading_for(mode, 40);
    std::vector<DirtyRect> dirty;
    size_t most = 0;
    size_t red = 0;
    for (uint32_t t = 0; t < 20000; t += 16) {
        sim.step(16, frame.target, rng, ended, dirty);
        most = std::max(most, sim.sparks_in_use());
        red = std::max(red, count_pixels(frame.target, [](Rgb c) {
                           return c.r > 180 && c.g < 100 && c.b < 100;
                       }));
    }
    CHECK(sim.shells_launched() == 1);
    CHECK(most > 0);
    CHECK(most <= kFireworksLevels[0].sparks_per_burst / 4);
    CHECK(red > 0);
    CHECK(sim.sparks_in_use() == 0);
}

TEST_CASE("a paused print launches nothing for an hour", "[screensaver][fireworks_sim]") {
    std::minstd_rand rng(15);
    FireworksSim sim;
    SimFrame frame(PixelFormat::RGB565);
    sim.init(frame.target, rng, 0, busy_pacing());
    const ClockReading running = print_reading_for(ClockMode::COUNTDOWN, 40);
    REQUIRE(run_show(sim, frame, rng, running, 5000) > 0);

    std::vector<DirtyRect> dirty;
    const ClockReading paused = print_reading_for(ClockMode::PAUSED, 40);
    const uint32_t before = sim.shells_launched();
    for (uint32_t t = 0; t < 3600u * 1000u; t += 100) {
        sim.step(100, frame.target, rng, paused, dirty);
    }
    CHECK(sim.shells_launched() == before);
    CHECK(sim.sparks_in_use() == 0);
    CHECK_FALSE(sim.finale_running());
    // Resuming owes nothing: at most the one shell that was due.
    CHECK(run_show(sim, frame, rng, running, 100) <= 1);
    CHECK_FALSE(sim.finale_running());
}

#endif // HELIX_ENABLE_SCREENSAVER
