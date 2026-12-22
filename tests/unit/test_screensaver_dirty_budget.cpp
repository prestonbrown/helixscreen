// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/screensaver_cost_model.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_frame.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_starfield.h"
#include "screensaver_starfield_sim.h"

#include <cstdint>
#include <random>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::DirtyRect;
using helix::ui::FrameTarget;
using helix::ui::StarfieldSim;
using StarAccess = StarfieldScreensaverTestAccess;
using helix::test::SaverLoad;

namespace {

/// A reading with no print: the sky as it flies between prints.
const helix::ui::ClockReading kNoPrint{};

// The panel a two-core board drives, so coverage is a fraction of the real canvas.
constexpr uint32_t kPanelW = 800;
constexpr uint32_t kPanelH = 480;
constexpr int64_t kPanelPx = static_cast<int64_t>(kPanelW) * kPanelH;

/// Flies `stars` for `frames` and averages what each frame asked to have redrawn.
SaverLoad measure(int stars, int frames) {
    std::vector<uint8_t> bytes(static_cast<size_t>(kPanelW) * kPanelH * 2, 0);
    FrameTarget target{bytes.data(), kPanelW * 2, kPanelW, kPanelH, helix::ui::PixelFormat::RGB565};
    std::minstd_rand rng(20260916);
    StarfieldSim sim;
    sim.init(target, rng, 0, kNoPrint);
    sim.set_active_count(stars);

    std::vector<DirtyRect> dirty;
    SaverLoad load;
    for (int f = 0; f < frames; f++) {
        sim.step(33, target, rng, kNoPrint, dirty);
        load.add_frame(dirty);
    }
    load.average_over(frames);
    return load;
}

} // namespace

// One box per moving star keeps a frame's redraw proportional to the stars that moved; one box
// spanning them all puts the whole canvas in every frame. The rungs are what the gate steps down.
TEST_CASE("every starfield rung redraws a sliver of the canvas, and the last fits two cores",
          "[screensaver][starfield][perf]") {
    StarfieldScreensaver saver;
    const size_t rungs = StarAccess::ladder_size(saver);
    REQUIRE(rungs >= 2);

    double previous = 0.0;
    for (size_t level = 0; level < rungs; level++) {
        const auto stars = static_cast<int>(StarAccess::star_count(saver, level));
        REQUIRE(stars > 0);
        const SaverLoad load = measure(stars, 240);
        const double coverage = 100.0 * load.pixels / static_cast<double>(kPanelPx);
        CAPTURE(level, coverage, load.areas);

        // Never more boxes than LVGL holds: past that it invalidates the whole screen.
        CHECK(load.areas <= static_cast<double>(stars));
        CHECK(load.areas <= static_cast<double>(helix::ui::kSaverMaxDirtyAreas));
        CHECK(coverage < 5.0);
        if (level > 0) {
            CHECK(load.cost() < previous);
        }
        previous = load.cost();
    }
    CHECK(previous < helix::test::budget_pct(2));
}

#endif // HELIX_ENABLE_SCREENSAVER
