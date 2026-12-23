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
#include "screensaver_fast_math.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_registry.h"

#include <algorithm>
#include <cmath>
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

using helix::ui::aqua_rings;
using helix::ui::AquaClockLayout;
using helix::ui::AquaDroplet;
using helix::ui::AquaLanding;
using helix::ui::AquaRings;
using helix::ui::AquaSim;
using helix::ui::AquaSplashes;
using helix::ui::AquaWater;
using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::kAquaLevelCount;
using helix::ui::kAquaLevels;
using helix::ui::kAquaMaxDroplets;
using helix::ui::layout_aqua_clock;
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

// Rings and layout

TEST_CASE("the rings fill through the day, the hour and the minute; a print takes the top one",
          "[screensaver][aqua][clock]") {
    const int32_t morning = 10 * 3600 + 30 * 60 + 15;
    const int32_t evening = 22 * 3600 + 30 * 60 + 15;
    struct Row {
        const char* name;
        int32_t seconds;
        bool use_24h;
        ClockMode mode;
        int progress;
        float hour, minute, top;
    };
    const Row rows[] = {
        {"a morning", morning, false, ClockMode::CLOCK, 0, 0.87535f, 0.50417f, 0.25f},
        {"evening, 24-hour", evening, true, ClockMode::CLOCK, 0, 0.93767f, 0.50417f, 0.25f},
        {"evening, 12-hour", evening, false, ClockMode::CLOCK, 0, 0.87535f, 0.50417f, 0.25f},
        {"midnight", 0, false, ClockMode::CLOCK, 0, 0.0f, 0.0f, 0.0f},
        {"printing", morning, false, ClockMode::COUNTDOWN, 42, 0.87535f, 0.50417f, 0.42f},
        {"paused", morning, false, ClockMode::PAUSED, 42, 0.87535f, 0.50417f, 0.42f},
        {"done", morning, false, ClockMode::DONE, 100, 0.87535f, 0.50417f, 1.0f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        ClockReading r = reading_at(row.seconds, row.use_24h);
        r.mode = row.mode;
        r.progress_pct = row.progress;
        const AquaRings rings = aqua_rings(r);
        CHECK(rings.hour == Catch::Approx(row.hour).margin(1e-4));
        CHECK(rings.minute == Catch::Approx(row.minute).margin(1e-4));
        CHECK(rings.top == Catch::Approx(row.top).margin(1e-4));
    }
}

TEST_CASE("the clock fits in the water at every drift and screen size",
          "[screensaver][aqua][clock]") {
    struct Size {
        int32_t w, h;
    };
    for (const Size s : {Size{800, 480}, Size{480, 320}, Size{1024, 600}, Size{480, 800}}) {
        CAPTURE(s.w, s.h);
        const int32_t reach_x = std::max(4, s.w / 25);
        const int32_t reach_y = std::max(4, s.h / 25);
        for (int32_t dx : {-reach_x, 0, reach_x}) {
            for (int32_t dy : {-reach_y, 0, reach_y}) {
                const AquaClockLayout l = layout_aqua_clock(s.w, s.h, dx, dy);
                CAPTURE(dx, dy);
                CHECK(l.bounds.x1 >= 0);
                CHECK(l.bounds.y1 >= 0);
                CHECK(l.bounds.x2 < s.w);
                CHECK(l.bounds.y2 < s.h);
                CHECK(l.text.y1 > l.hour_cy + l.ring_r);
                CHECK(l.top_cy + l.top_r < l.hour_cy - l.ring_r);
                // AM/PM sits inside the top ring: no corner pixel of its box reaches the
                // ring's antialiased inner edge, and the box holds a legible line.
                const float edge =
                    static_cast<float>(l.top_r) - static_cast<float>(l.ring_width) / 2.0f - 0.5f;
                for (const int32_t x : {l.meridiem.x1, l.meridiem.x2}) {
                    for (const int32_t y : {l.meridiem.y1, l.meridiem.y2}) {
                        CHECK(std::hypot(static_cast<float>(x - l.top_cx) + 0.5f,
                                         static_cast<float>(y - l.top_cy) + 0.5f) < edge);
                    }
                }
                CHECK(l.meridiem.y2 - l.meridiem.y1 + 1 >= 7);
                CHECK(l.meridiem.x2 - l.meridiem.x1 > l.meridiem.y2 - l.meridiem.y1);
                CHECK(l.hour_cx + l.ring_r < l.minute_cx - l.ring_r);
                // Two digits side by side fit inside a ring.
                const int32_t digits_w =
                    2 * static_cast<int32_t>(std::lround(1.06f * l.digit_unit));
                CHECK(digits_w < 2 * l.ring_r - 2 * l.ring_width);
            }
        }
    }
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

TEST_CASE("every pixel an aqua frame changes lies in one of its dirty boxes",
          "[screensaver][aqua]") {
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    CAPTURE(static_cast<int>(format));
    TestFrame frame(400, 240, format);
    std::minstd_rand rng(3);
    AquaSim sim;
    int32_t sod = 9 * 3600 + 59 * 60 + 50;
    sim.init(frame.target, rng, 1, reading_at(sod));
    std::vector<DirtyRect> dirty;
    size_t changed = 0;
    size_t uncovered = 0;
    for (int i = 0; i < 60; i++) {
        sod += i % 30 == 0 ? 1 : 0;
        const std::vector<uint8_t> before = frame.bytes;
        sim.step(33, frame.target, rng, reading_at(sod), dirty);
        const auto d = diff_against(before, frame, dirty);
        changed += d.changed;
        uncovered += d.uncovered;
    }
    REQUIRE(changed > 0);
    CHECK(uncovered == 0);
    CHECK(frame.padding_intact());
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

/// Mean |byte change| between consecutive 50 ms frames of `sim`, over `frames` frames.
double mean_change(AquaSim& sim, TestFrame& frame, std::minstd_rand& rng, const ClockReading& r,
                   int frames) {
    std::vector<DirtyRect> dirty;
    double sum = 0.0;
    for (int i = 0; i < frames; i++) {
        const std::vector<uint8_t> before = frame.bytes;
        sim.step(50, frame.target, rng, r, dirty);
        for (size_t b = 0; b < before.size(); b++) {
            sum += std::abs(static_cast<int>(before[b]) - static_cast<int>(frame.bytes[b]));
        }
    }
    return sum / static_cast<double>(frames) / static_cast<double>(frame.bytes.size());
}

TEST_CASE("aqua still moves smoothly thirty days into a run", "[screensaver][aqua]") {
    TestFrame frame(400, 240, PixelFormat::XRGB8888);
    std::minstd_rand rng(3);
    AquaSim sim;
    const ClockReading r = reading_at(9 * 3600);
    sim.init(frame.target, rng, 1, r);
    mean_change(sim, frame, rng, r, 40);
    const double early = mean_change(sim, frame, rng, r, 40);
    AquaSimTestAccess::skip_to(sim, 30.0 * 86400.0 * helix::ui::kAquaTimeScale);
    mean_change(sim, frame, rng, r, 40);
    const double late = mean_change(sim, frame, rng, r, 40);
    CAPTURE(early, late);
    REQUIRE(early > 0.05);
    CHECK(late > 0.5 * early);
    CHECK(late < 2.0 * early);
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
