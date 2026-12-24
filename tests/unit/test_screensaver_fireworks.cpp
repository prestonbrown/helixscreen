// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/screensaver_sim_kit.h"
#include "screensaver_fireworks_sim.h"

#include <random>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::print_reading_for;
using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::FireworksSim;
using helix::ui::kFireworksLevelCount;
using helix::ui::PixelFormat;

namespace {

constexpr uint32_t W = 320;
constexpr uint32_t H = 200;

/// A frame of the size every fireworks sim test draws.
struct SimFrame : helix::test::TestFrame {
    explicit SimFrame(PixelFormat format) : TestFrame(W, H, format) {}
};

} // namespace

// The print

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

#endif // HELIX_ENABLE_SCREENSAVER
