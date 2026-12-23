// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_clock.h"
#include "screensaver_highfly.h"
#include "screensaver_highfly_sim.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace helix::ui {

/// Moves a HighFlySim's clocks, for runs far longer than a test can step through.
class HighFlySimTestAccess {
  public:
    static void skip_to(HighFlySim& sim, double t) {
        const double delta = t - sim.t_;
        sim.t_ = t;
        sim.fly_start_s_ += delta;
        sim.next_tower_at_ += delta;
        for (auto& tower : sim.towers_) {
            tower.entered_s += delta;
        }
    }
    /// Moves the next fly-through's start to `t` seconds into the run.
    static void set_fly_start(HighFlySim& sim, double t) {
        sim.fly_start_s_ = t;
    }
    /// Flattens the wisp table, so a fly-through shows its interior alone.
    static void still_wisps(HighFlySim& sim) {
        std::fill(sim.wisp_.begin(), sim.wisp_.end(), 0.0f);
    }
    /// Makes the next step repaint the whole canvas, as the first frame does.
    static void repaint_all(HighFlySim& sim) {
        sim.painted_ = false;
    }
    static const HighFlyTexture& band(const HighFlySim& sim) {
        return sim.band_;
    }
};

/// Reads the text lines a HighFlyScreensaver owns.
class HighFlyScreensaverTestAccess {
  public:
    static const SaverLabel& date_line(const HighFlyScreensaver& saver) {
        return saver.date_line_;
    }
    static const SaverLabel& day_line(const HighFlyScreensaver& saver) {
        return saver.day_line_;
    }
};

} // namespace helix::ui

using helix::ui::ClockInput;
using helix::ui::ClockMode;
using helix::ui::ClockPrintPhase;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::HighFlyClockLayout;
using helix::ui::HighFlyScreensaver;
using helix::ui::HighFlyScreensaverTestAccess;
using helix::ui::HighFlySim;
using helix::ui::HighFlySimTestAccess;
using helix::ui::kHighflyLevelCount;
using helix::ui::kHighflyTowerVariants;
using helix::ui::layout_highfly_clock;
using helix::ui::PixelFormat;
using helix::ui::PixelWriter;
using helix::ui::Rgb;

using helix::test::covers;
using helix::test::diff_against;
using helix::test::reading_at;
using helix::test::TestFrame;

namespace {

float red_over_blue(Rgb c) {
    return static_cast<float>(c.r) / static_cast<float>(std::max<int>(c.b, 1));
}

/// Hue in degrees, 0 to 360.
float hue(Rgb c) {
    const float r = c.r / 255.0f;
    const float g = c.g / 255.0f;
    const float b = c.b / 255.0f;
    const float hi = std::max({r, g, b});
    const float d = hi - std::min({r, g, b});
    if (d <= 0.0f) {
        return 0.0f;
    }
    float h = hi == r   ? std::fmod((g - b) / d, 6.0f)
              : hi == g ? (b - r) / d + 2.0f
                        : (r - g) / d + 4.0f;
    h *= 60.0f;
    return h < 0.0f ? h + 360.0f : h;
}

float hue_apart(float a, float b) {
    const float d = std::fabs(a - b);
    return std::min(d, 360.0f - d);
}

/// A print's reading at 14:00 in 12-hour time, `mode` at `pct`, an hour and two minutes left.
ClockReading print_reading(ClockMode mode, int32_t pct) {
    ClockReading r = reading_at(14 * 3600);
    r.mode = mode;
    r.progress_pct = pct;
    r.has_countdown = mode == ClockMode::COUNTDOWN || mode == ClockMode::PAUSED;
    r.countdown_s = r.has_countdown ? 3725 : 0;
    r.eta_minute_of_day = 15 * 60 + 2;
    return r;
}

} // namespace

// Clock layout

TEST_CASE("the high fly clock and end words fit every screen at the widest drift",
          "[screensaver][highfly][clock]") {
    using helix::ui::highfly_word_boxes;
    struct Size {
        int32_t w, h;
    };
    for (const Size s : {Size{800, 480}, Size{480, 272}, Size{400, 240}, Size{480, 320},
                         Size{1024, 600}, Size{480, 800}}) {
        CAPTURE(s.w, s.h);
        const int32_t reach_x = std::max(4, s.w / 25);
        const int32_t reach_y = std::max(4, s.h / 25);
        for (int32_t dx : {-reach_x, 0, reach_x}) {
            for (int32_t dy : {-reach_y, 0, reach_y}) {
                CAPTURE(dx, dy);
                const HighFlyClockLayout l = layout_highfly_clock(s.w, s.h, dx, dy);
                CHECK(l.bounds.x1 >= 0);
                CHECK(l.bounds.y1 >= 0);
                CHECK(l.bounds.x2 < s.w);
                CHECK(l.bounds.y2 < s.h);
                CHECK(l.date_line.x2 > l.date_line.x1);
                for (const DirtyRect& line : {l.date_line, l.day_line}) {
                    for (const DirtyRect& d : l.digits) {
                        CHECK_FALSE(line.intersects(d));
                    }
                    CHECK_FALSE(line.intersects(l.meridiem));
                }
                // The end words stand where the numerals do, at their size.
                const int32_t center = l.digits[0].x1 + l.digits[4].x2;
                for (const ClockMode m :
                     {ClockMode::DONE, ClockMode::FAILED, ClockMode::CANCELLED}) {
                    const char* word = helix::ui::highfly_word(print_reading(m, 100));
                    CAPTURE(word);
                    const size_t count = std::strlen(word);
                    REQUIRE(count <= helix::ui::kHighflyWordMax);
                    const auto boxes = highfly_word_boxes(l, count);
                    CHECK(std::abs(boxes[0].x1 + boxes[count - 1].x2 - center) <= 2);
                    for (size_t i = 0; i < count; i++) {
                        CHECK(boxes[i].y1 == l.digits[0].y1);
                        CHECK(boxes[i].y2 == l.digits[0].y2);
                        CHECK(boxes[i].x2 - boxes[i].x1 == l.digits[0].x2 - l.digits[0].x1);
                        CHECK(boxes[i].x1 >= l.digits[0].x1);
                        CHECK(boxes[i].x2 <= l.digits[4].x2);
                        CHECK(boxes[i].x1 - l.halo >= 0);
                        CHECK(boxes[i].x2 + l.halo < s.w);
                        if (i > 0) {
                            CHECK(boxes[i].x1 > boxes[i - 1].x2);
                        }
                    }
                }
            }
        }
    }
}

// HighFlySim

// [slow]: many rendered frames.
TEST_CASE("every changed high fly pixel is in a dirty box, through towers, a busy drift and a "
          "fly-through",
          "[screensaver][highfly][slow]") {
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    CAPTURE(static_cast<int>(format));
    const ClockReading r = reading_at(10 * 3600);
    constexpr int32_t kW = 100;
    constexpr int32_t kH = 60;
    // Find a drift step with both towers up; the towers' schedule does not depend on when the
    // fly-through comes, so a probe run with none finds it.
    double drift_at = -1.0;
    {
        TestFrame probe_frame(kW, kH, PixelFormat::RGB565);
        std::minstd_rand rng(3);
        HighFlySim probe;
        probe.init(probe_frame.target, rng, 0, r);
        HighFlySimTestAccess::set_fly_start(probe, 4000.0);
        std::vector<DirtyRect> dirty;
        DirtyRect clock = probe.clock_layout().bounds;
        for (int i = 0; i < 6000 && drift_at < 0.0; i++) {
            probe.step(100, probe_frame.target, rng, r, dirty);
            if (!(probe.clock_layout().bounds == clock)) {
                clock = probe.clock_layout().bounds;
                if (probe.towers_visible() == 2) {
                    drift_at = probe.elapsed_s();
                }
            }
        }
    }
    REQUIRE(drift_at > 0.0);

    TestFrame frame(kW, kH, format);
    std::minstd_rand rng(3);
    HighFlySim sim;
    sim.init(frame.target, rng, 0, r);
    // The cloud ahead shows for about 32 s before its whiteout: put that over the drift step.
    HighFlySimTestAccess::set_fly_start(sim, drift_at + 20.0);
    std::vector<DirtyRect> dirty;
    bool busy_drift = false;
    size_t missed = 0;
    size_t changed = 0;
    size_t uncovered = 0;
    for (int i = 0; i < 6000; i++) {
        // Where the towers and the clock were: each frame's dirty boxes must cover all of it,
        // or the old pixels stay on screen as a strip.
        std::vector<DirtyRect> was;
        for (size_t t = 0; t < 2; t++) {
            const DirtyRect b = sim.tower_box(t);
            if (!b.empty()) {
                was.push_back({b.x1 * 2, b.y1 * 2, b.x2 * 2 + 1, b.y2 * 2 + 1});
            }
        }
        const DirtyRect clock_before = sim.clock_layout().bounds;
        was.push_back(clock_before);
        const std::vector<uint8_t> before = frame.bytes;
        sim.step(100, frame.target, rng, r, dirty);
        const auto d = diff_against(before, frame, dirty);
        changed += d.changed;
        uncovered += d.uncovered;
        const bool drifted = !(sim.clock_layout().bounds == clock_before);
        if (drifted) {
            busy_drift = busy_drift || (sim.towers_visible() == 2 && sim.next_fly_s() < 32.0f);
        }
        for (const DirtyRect& w : was) {
            for (int32_t y = std::max(0, w.y1); y <= std::min(kH - 1, w.y2); y++) {
                for (int32_t x = std::max(0, w.x1); x <= std::min(kW - 1, w.x2); x++) {
                    missed += covers(dirty, x, y) ? 0 : 1;
                }
            }
        }
        if (sim.fly_since_s() >= 0.0f) {
            break; // the whiteout repaints everything anyway
        }
    }
    CHECK(sim.fly_since_s() >= 0.0f);
    REQUIRE(changed > 0);
    CHECK(uncovered == 0);
    CHECK(missed == 0);
    CHECK(busy_drift);
    CHECK(frame.padding_intact());
}

// [slow]: many rendered frames.
TEST_CASE(
    "high fly frames and step-downs never grow the heap, and the still rung keeps only the clock",
    "[screensaver][highfly][slow]") {
    // The full-size budget is the first rung's, and the last rung starts already still. Every
    // starting rung in between is held to the same bound at a small size by the sim contract.
    const size_t start = GENERATE(size_t{0}, kHighflyLevelCount - 1);
    CAPTURE(start);
    TestFrame frame(800, 480, PixelFormat::XRGB8888);
    std::minstd_rand rng(3);
    HighFlySim sim;
    const ClockReading r = reading_at(10 * 3600);
    sim.init(frame.target, rng, start, r);
    std::vector<DirtyRect> dirty;
    const size_t heap = sim.heap_bytes();
    CHECK(heap <= 4736u * 1024u);
    for (size_t level = start; level < kHighflyLevelCount; level++) {
        sim.request_level(level);
        for (int i = 0; i < 20; i++) {
            sim.step(level + 1 == kHighflyLevelCount ? 250 : 33, frame.target, rng, r, dirty);
            CHECK(sim.heap_bytes() <= heap);
        }
    }
    // The still rung has painted its scene and holds just what redraws the clock.
    const size_t still = sim.heap_bytes();
    if (start + 1 < kHighflyLevelCount) {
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

// Print progress

// [slow]: many rendered frames.
TEST_CASE("the sky repaints per palette step, not per frame",
          "[screensaver][highfly][clock][slow]") {
    TestFrame frame(200, 120, PixelFormat::XRGB8888);
    std::minstd_rand rng(3);
    HighFlySim sim;
    ClockReading r = print_reading(ClockMode::COUNTDOWN, 0);
    // The still rung repaints the sky only when it changes.
    sim.init(frame.target, rng, kHighflyLevelCount - 1, r);
    const PixelWriter w(frame.target);
    const Rgb start = w.get(100, 2);
    std::vector<DirtyRect> dirty;
    const DirtyRect whole = DirtyRect::whole(200, 120);
    size_t full = 0;
    for (int pct = 0; pct <= 100; pct++) {
        r.progress_pct = pct;
        for (int i = 0; i < 2; i++) {
            sim.step(250, frame.target, rng, r, dirty);
            full += std::count(dirty.begin(), dirty.end(), whole) > 0 ? 1 : 0;
        }
    }
    CHECK(full >= static_cast<size_t>(helix::ui::kHighflyPaletteSteps));
    CHECK(full <= static_cast<size_t>(helix::ui::kHighflyPaletteSteps) + 3);
    CHECK(red_over_blue(w.get(100, 2)) > red_over_blue(start) + 0.5f);
}

// [slow]: many rendered frames.
TEST_CASE("one print's life: the sky warms in steps, a pause slows, the finish flies into the "
          "sunset",
          "[screensaver][highfly][clock][slow]") {
    using helix::ui::highfly_palette;
    using helix::ui::HighFlyTexture;
    using helix::ui::kHighflyDay;
    using helix::ui::kHighflyGolden;
    using helix::ui::kHighflySunset;
    constexpr int32_t kW = 200;
    constexpr int32_t kH = 120;
    TestFrame frame(kW, kH, PixelFormat::XRGB8888);
    std::minstd_rand rng(3);
    HighFlySim sim;
    const ClockReading idle = reading_at(10 * 3600);
    sim.init(frame.target, rng, 0, idle);
    const PixelWriter w(frame.target);
    const auto sky = [&w] { return w.get(kW / 2, 2); };
    const std::vector<uint8_t> day_tower = sim.tower_texture(0).rgba;
    const std::vector<uint8_t> day_band = HighFlySimTestAccess::band(sim).rgba;
    // Every fully sunlit texel shows the palette's lit color at its coverage, premultiplied.
    const auto lit_texels = [](const HighFlyTexture& t, Rgb lit) {
        size_t n = 0;
        size_t off = 0;
        const auto near = [](uint8_t got, uint8_t want, int32_t a) {
            return std::abs(static_cast<int32_t>(got) - (want * a + 127) / 255) <= 1;
        };
        for (size_t i = 0; i < static_cast<size_t>(t.w) * t.h; i++) {
            const auto x = static_cast<int32_t>(i % static_cast<size_t>(t.w));
            const auto y = static_cast<int32_t>(i / static_cast<size_t>(t.w));
            const int32_t a = t.rgba[i * 4 + 3];
            if (t.shade_at(x, y) == 255 && a >= 128) {
                n++;
                const bool on = near(t.rgba[i * 4], lit.r, a) &&
                                near(t.rgba[i * 4 + 1], lit.g, a) &&
                                near(t.rgba[i * 4 + 2], lit.b, a);
                off += on ? 0 : 1;
            }
        }
        CAPTURE(n, off);
        CHECK(n > 20);
        CHECK(off == 0);
    };
    lit_texels(sim.tower_texture(0), kHighflyDay.lit);

    // The sky warms with progress.
    ClockReading r = print_reading(ClockMode::COUNTDOWN, 0);
    std::vector<DirtyRect> dirty;
    sim.step(100, frame.target, rng, r, dirty);
    const float first_light = red_over_blue(sky());
    for (int pct = 0; pct <= 100; pct++) {
        r.progress_pct = pct;
        for (int i = 0; i < 3; i++) {
            sim.step(100, frame.target, rng, r, dirty);
        }
    }
    CHECK(red_over_blue(sky()) > first_light + 0.5f);

    // The towers and the far band wear the palette the sky reached.
    const Rgb golden_lit = highfly_palette(print_reading(ClockMode::COUNTDOWN, 100)).lit;
    REQUIRE_FALSE(golden_lit == kHighflyDay.lit);
    for (size_t v = 0; v < kHighflyTowerVariants; v++) {
        CAPTURE(v);
        lit_texels(sim.tower_texture(v), golden_lit);
    }
    CHECK(sim.tower_texture(0).rgba != day_tower);
    CHECK(HighFlySimTestAccess::band(sim).rgba != day_band);

    const ClockReading paused = print_reading(ClockMode::PAUSED, 100);
    for (int i = 0; i < 100; i++) {
        sim.step(100, frame.target, rng, paused, dirty);
    }
    const double from = sim.elapsed_s();
    for (int i = 0; i < 100; i++) {
        sim.step(100, frame.target, rng, paused, dirty);
    }
    CHECK(sim.elapsed_s() - from == Catch::Approx(10.0 * helix::ui::kHighflyPausedSpeed));

    // The finish flies through a cloud and comes out under the sunset.
    REQUIRE(sim.fly_since_s() < 0.0f);
    const ClockReading done = print_reading(ClockMode::DONE, 100);
    sim.step(100, frame.target, rng, done, dirty);
    CHECK(sim.fly_since_s() >= 0.0f);
    CHECK(sim.fly_since_s() < 0.2f);
    for (int i = 0; i < 100 && sim.fly_since_s() >= 0.0f; i++) {
        sim.step(100, frame.target, rng, done, dirty);
    }
    REQUIRE(sim.fly_since_s() < 0.0f);
    const float h = hue(sky());
    CAPTURE(h, hue(kHighflySunset.glow), hue(kHighflyGolden.glow));
    CHECK(hue_apart(h, hue(kHighflySunset.glow)) < 12.0f);
    CHECK(hue_apart(h, hue(kHighflySunset.glow)) < hue_apart(h, hue(kHighflyGolden.glow)));

    sim.step(100, frame.target, rng, idle, dirty);
    CHECK(sim.tower_texture(0).rgba == day_tower);
    CHECK(HighFlySimTestAccess::band(sim).rgba == day_band);

    // A saver started during a print opens in its state.
    sim.init(frame.target, rng, 3, print_reading(ClockMode::COUNTDOWN, 100));
    CHECK(red_over_blue(sky()) > first_light + 0.5f);
    sim.init(frame.target, rng, 3, print_reading(ClockMode::PAUSED, 40));
    sim.step(100, frame.target, rng, print_reading(ClockMode::PAUSED, 40), dirty);
    CHECK(sim.elapsed_s() == Catch::Approx(0.1 * helix::ui::kHighflyPausedSpeed).margin(0.002));
    // Already finished before it started: no finish to fly through a cloud for.
    sim.init(frame.target, rng, 3, done);
    sim.step(100, frame.target, rng, done, dirty);
    CHECK(sim.fly_since_s() < 0.0f);
}

// HighFlyScreensaver

TEST_CASE_METHOD(LVGLTestFixture,
                 "a changed high fly text line waits for a frame that repaints under it",
                 "[screensaver][highfly]") {
    HighFlyScreensaver ss;
    ScreensaverStopOnExit<HighFlyScreensaver> stop_on_exit{ss};
    ClockInput reported;
    reported.seconds_of_day = 14 * 3600;
    ss.set_input_source([&reported] { return reported; });
    // The still rung repaints only when the clock face changes, so a frame with the same
    // time repaints nothing.
    ss.set_start_level(kHighflyLevelCount - 1);
    ss.start();
    REQUIRE(ss.is_active());
    advance_saver(ss, 250);
    const std::string date = HighFlyScreensaverTestAccess::date_line(ss).text();
    REQUIRE_FALSE(date.empty());

    reported.print.phase = ClockPrintPhase::PRINTING;
    reported.print.remaining_s = 4320;
    advance_saver(ss, 250);
    REQUIRE(ss.clock().mode() == ClockMode::COUNTDOWN);
    CHECK(HighFlyScreensaverTestAccess::date_line(ss).text() == date);

    reported.seconds_of_day += 1;
    advance_saver(ss, 250);
    CHECK(HighFlyScreensaverTestAccess::date_line(ss).text().rfind("ETA ", 0) == 0);
}

#endif // HELIX_ENABLE_SCREENSAVER
