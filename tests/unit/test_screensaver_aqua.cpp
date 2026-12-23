// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/aqua_sim_test_access.h"
#include "../test_helpers/saver_workers_test_access.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "../test_helpers/thread_probes.h"
#include "screensaver_aqua.h"
#include "screensaver_aqua_sim.h"

#include <cstring>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace helix::ui {

/// Reads the text line an AquaScreensaver owns.
class AquaScreensaverTestAccess {
  public:
    static const SaverLabel& line(const AquaScreensaver& saver) {
        return saver.line_;
    }
    static const SaverLabel& meridiem(const AquaScreensaver& saver) {
        return saver.meridiem_;
    }
};

} // namespace helix::ui

using helix::ui::AquaScreensaver;
using helix::ui::AquaScreensaverTestAccess;
using helix::ui::AquaSimTestAccess;
using helix::ui::ClockInput;
using helix::ui::ClockPrintPhase;

using helix::ui::AquaDroplet;
using helix::ui::AquaLanding;
using helix::ui::AquaSim;
using helix::ui::AquaSplashes;
using helix::ui::AquaWater;
using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::kAquaLevelCount;
using helix::ui::kAquaLevels;
using helix::ui::kAquaMaxDroplets;
using helix::ui::PixelFormat;

using helix::test::bytes_differing;
using helix::test::diff_against;
using helix::test::reading_at;
using helix::test::TestFrame;

namespace {

/// A calm tank: a grid that was never evaluated is flat at height 0.
AquaWater calm_water() {
    AquaWater water;
    std::minstd_rand rng(1);
    water.init(rng, 40, 16, 0.42f);
    return water;
}

} // namespace

TEST_CASE("a droplet in flight never expires on a timer", "[screensaver][aqua][droplets]") {
    AquaWater water = calm_water();
    AquaSplashes splashes;
    splashes.init(kAquaMaxDroplets);
    AquaDroplet drop;
    drop.y = 0.5f;
    drop.z = 5.0f;
    drop.vy = 5.0f;
    REQUIRE(splashes.emit(drop));
    float t = 0.0f;
    bool landed = false;
    std::vector<AquaLanding> landings;
    while (t < 10.0f) {
        const bool was_up = splashes.droplets().size() == 1;
        landings.clear();
        splashes.move(0.01f, water, &landings);
        t += 0.01f;
        if (!splashes.droplets().empty()) {
            CHECK(splashes.droplets()[0].y >= 0.0f);
        } else {
            REQUIRE(was_up);
            REQUIRE(landings.size() == 1);
            CHECK(landings[0].y < 0.0f);
            landed = true;
            break;
        }
        if (t > 2.49f && t < 2.51f) {
            CHECK(splashes.droplets().size() == 1);
        }
    }
    CHECK(landed);
    CHECK(t > 2.5f);
}

// AquaSim

TEST_CASE("aqua draws the same frames on several lanes as on one", "[screensaver][aqua]") {
    const size_t lanes = GENERATE(size_t{2}, size_t{3});
    const bool every_column = GENERATE(true, false);
    CAPTURE(lanes, every_column);
    const ClockReading r = reading_at(9 * 3600);
    // 333 internal columns at scale 2: lanes of unequal width.
    TestFrame one_frame(666, 300, PixelFormat::XRGB8888);
    TestFrame many_frame(666, 300, PixelFormat::XRGB8888);
    std::minstd_rand one_rng(5);
    std::minstd_rand many_rng(5);
    AquaSim one;
    AquaSim many;
    AquaSimTestAccess::set_shade_every_column(one, every_column);
    AquaSimTestAccess::set_shade_every_column(many, every_column);
    one.init(one_frame.target, one_rng, 0, r);
    many.set_lanes(lanes);
    many.init(many_frame.target, many_rng, 0, r);
    std::vector<DirtyRect> one_dirty;
    std::vector<DirtyRect> many_dirty;
    size_t differing_frames = 0;
    for (int i = 0; i < 8; i++) {
        one.step(33, one_frame.target, one_rng, r, one_dirty);
        many.step(33, many_frame.target, many_rng, r, many_dirty);
        differing_frames += one_frame.bytes == many_frame.bytes ? 0 : 1;
    }
    CHECK(differing_frames == 0);
    CHECK(many.renderer().shaded() == one.renderer().shaded());
}

#if defined(__linux__)
TEST_CASE("aqua's lanes keep to the given cores, the caller keeps its own, and one lane ends "
          "the lane threads",
          "[screensaver][aqua][saver_workers]") {
    const std::set<int> before = helix::test::calling_thread_cpus();
    REQUIRE_FALSE(before.empty());
    const int fast = *before.rbegin();
    const int threads_before = helix::test::threads_named("helix-saver-");
    const ClockReading r = reading_at(9 * 3600);
    TestFrame frame(320, 192, PixelFormat::XRGB8888);
    std::minstd_rand rng(5);
    AquaSim sim;
    sim.set_lanes(2, {fast});
    sim.init(frame.target, rng, 0, r);
    std::vector<DirtyRect> dirty;
    sim.step(33, frame.target, rng, r, dirty);
    CHECK(helix::test::calling_thread_cpus() == before);
    CHECK(helix::test::threads_named("helix-saver-") == threads_before + 1);
    sim.set_lanes(1);
    CHECK(helix::test::threads_named_settled("helix-saver-", threads_before) == threads_before);
    sim.step(33, frame.target, rng, r, dirty);
    CHECK(helix::test::threads_named("helix-saver-") == threads_before);
    CHECK(helix::test::calling_thread_cpus() == before);
}
#endif

TEST_CASE_METHOD(LVGLTestFixture,
                 "an aqua saver refused a lane thread draws on one and reports one thread",
                 "[screensaver][aqua][saver_workers]") {
    helix::test::SaverWorkersFailingThreads failing(1);
    AquaScreensaver ss;
    ScreensaverStopOnExit<AquaScreensaver> stop_on_exit{ss};
    ss.set_threads(2);
    REQUIRE(ss.threads() == 2);
    ss.start();
    REQUIRE(ss.is_active());
    advance_saver(ss, 33);
    CHECK(static_cast<const helix::ui::SaverBase&>(ss).max_threads() == 1);
    CHECK(ss.threads() == 1);
    advance_saver(ss, 33);
    CHECK(ss.is_active());
}

TEST_CASE("the ladder steps to coarser water and ends standing still", "[screensaver][aqua]") {
    CHECK(kAquaLevels[0].period_ms == helix::ui::kSaverFastPeriod);
    for (size_t i = 1; i < kAquaLevelCount; i++) {
        CHECK(kAquaLevels[i].period_ms >= kAquaLevels[i - 1].period_ms);
    }
    CHECK(kAquaLevels[kAquaLevelCount - 1].still);

    TestFrame frame(400, 240, PixelFormat::RGB565);
    std::minstd_rand rng(3);
    AquaSim sim;
    int32_t sod = 9 * 3600 + 15 * 60;
    sim.init(frame.target, rng, kAquaLevelCount - 1, reading_at(sod));
    std::vector<DirtyRect> dirty;
    sim.step(250, frame.target, rng, reading_at(sod), dirty);
    for (int i = 0; i < 10; i++) {
        const std::vector<uint8_t> before = frame.bytes;
        sim.step(250, frame.target, rng, reading_at(sod), dirty);
        CHECK(dirty.empty());
        CHECK(bytes_differing(frame.bytes, before) == 0);
    }
    const DirtyRect clock = sim.clock_layout().bounds;
    const std::vector<uint8_t> before = frame.bytes;
    sim.step(250, frame.target, rng, reading_at(sod + 60), dirty);
    REQUIRE_FALSE(dirty.empty());
    for (const DirtyRect& d : dirty) {
        CHECK(d.x1 >= clock.x1);
        CHECK(d.y1 >= clock.y1);
        CHECK(d.x2 <= clock.x2);
        CHECK(d.y2 <= clock.y2);
    }
    const auto d = diff_against(before, frame, dirty);
    CHECK(d.changed > 0);
    CHECK(d.uncovered == 0);
}

TEST_CASE("aqua frames and step-downs never grow the heap, and the still rung keeps only the clock",
          "[screensaver][aqua]") {
    const size_t start = GENERATE(range(size_t{0}, kAquaLevelCount));
    CAPTURE(start);
    TestFrame frame(800, 480, PixelFormat::XRGB8888);
    std::minstd_rand rng(3);
    AquaSim sim;
    const ClockReading r = reading_at(9 * 3600);
    sim.init(frame.target, rng, start, r);
    std::vector<DirtyRect> dirty;
    const size_t heap = sim.heap_bytes();
    CHECK(heap <= 1536u * 1024u);
    for (size_t level = start; level < kAquaLevelCount; level++) {
        sim.request_level(level);
        for (int i = 0; i < 20; i++) {
            sim.step(level + 1 == kAquaLevelCount ? 250 : 33, frame.target, rng, r, dirty);
            CHECK(sim.heap_bytes() <= heap);
        }
    }
    // The still rung has painted its scene and holds just what redraws the clock.
    const size_t still = sim.heap_bytes();
    if (start + 1 < kAquaLevelCount) {
        CHECK(still * 2 < heap);
    }

    // A finer rung asked for afterwards builds the scene again and draws it whole.
    sim.request_level(1);
    sim.step(33, frame.target, rng, r, dirty);
    CHECK(sim.heap_bytes() > still);
    CHECK(dirty.size() == 1);
    CHECK(dirty[0] == DirtyRect::whole(800, 480));
    sim.clear();
    CHECK(sim.heap_bytes() == 0);
}

// AquaScreensaver

TEST_CASE_METHOD(LVGLTestFixture, "the aqua saver shows the print its source reports",
                 "[screensaver][aqua]") {
    AquaScreensaver ss;
    ScreensaverStopOnExit<AquaScreensaver> stop_on_exit{ss};
    ClockInput reported;
    reported.seconds_of_day = 14 * 3600;
    reported.print.phase = ClockPrintPhase::PRINTING;
    reported.print.remaining_s = 4320;
    reported.print.progress_pct = 40;
    ss.set_input_source([&reported] { return reported; });
    ss.start();
    REQUIRE(ss.is_active());
    CHECK(ss.clock().mode() == ClockMode::COUNTDOWN);
    CHECK(AquaScreensaverTestAccess::line(ss).text().rfind("ETA ", 0) == 0);
    // The rings read 02:00 in the afternoon.
    CHECK(AquaScreensaverTestAccess::meridiem(ss).text() == "PM");
    reported.use_24h = true;
    advance_saver(ss, 1100);
    CHECK(AquaScreensaverTestAccess::meridiem(ss).text().empty());

    reported.print.phase = ClockPrintPhase::PAUSED;
    advance_saver(ss, 33);
    CHECK(ss.clock().mode() == ClockMode::PAUSED);

    reported.print.phase = ClockPrintPhase::NONE;
    reported.print.remaining_s = -1;
    advance_saver(ss, 33);
    CHECK(ss.clock().mode() == ClockMode::CLOCK);
    CHECK(AquaScreensaverTestAccess::line(ss).text().rfind("ETA ", 0) == std::string::npos);
}

#endif // HELIX_ENABLE_SCREENSAVER
