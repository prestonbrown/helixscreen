// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "helix/ui/text_metrics.h"
#include "screensaver_clock.h"
#include "screensaver_highfly.h"
#include "screensaver_highfly_sim.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_registry.h"
#include "theme_manager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <random>
#include <string>
#include <tuple>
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
using helix::ui::kHighflyLevels;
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

float luminance(Rgb c) {
    return 0.299f * c.r + 0.587f * c.g + 0.114f * c.b;
}

float red_over_blue(Rgb c) {
    return static_cast<float>(c.r) / static_cast<float>(std::max<int>(c.b, 1));
}

float saturation(Rgb c) {
    const int hi = std::max({c.r, c.g, c.b});
    const int lo = std::min({c.r, c.g, c.b});
    return hi == 0 ? 0.0f : static_cast<float>(hi - lo) / static_cast<float>(hi);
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

TEST_CASE("high fly still moves smoothly thirty days into a run", "[screensaver][highfly]") {
    // Per-frame change at a rung with no layers, so the deck's scroll is most of it: it must
    // keep coming every frame, not in occasional jumps between still frames.
    const auto changes = [](HighFlySim& sim, TestFrame& frame, std::minstd_rand& rng,
                            const ClockReading& r, int frames) {
        std::vector<DirtyRect> dirty;
        std::vector<double> out;
        for (int i = 0; i < frames; i++) {
            const std::vector<uint8_t> before = frame.bytes;
            sim.step(50, frame.target, rng, r, dirty);
            double sum = 0.0;
            for (size_t b = 0; b < before.size(); b++) {
                sum += std::abs(static_cast<int>(before[b]) - static_cast<int>(frame.bytes[b]));
            }
            out.push_back(sum / static_cast<double>(frame.bytes.size()));
        }
        return out;
    };
    const auto mean = [](const std::vector<double>& v) {
        double sum = 0.0;
        for (const double x : v) {
            sum += x;
        }
        return sum / static_cast<double>(v.size());
    };
    REQUIRE(kHighflyLevels[2].layers == 0);
    TestFrame frame(400, 240, PixelFormat::XRGB8888);
    std::minstd_rand rng(3);
    HighFlySim sim;
    const ClockReading r = reading_at(10 * 3600);
    sim.init(frame.target, rng, 2, r);
    changes(sim, frame, rng, r, 20);
    const std::vector<double> early = changes(sim, frame, rng, r, 40);
    HighFlySimTestAccess::skip_to(sim, 30.0 * 86400.0);
    changes(sim, frame, rng, r, 20);
    const std::vector<double> late = changes(sim, frame, rng, r, 40);
    const double early_mean = mean(early);
    const double late_mean = mean(late);
    CAPTURE(early_mean, late_mean);
    REQUIRE(early_mean > 0.05);
    CHECK(late_mean > 0.5 * early_mean);
    CHECK(late_mean < 2.0 * early_mean);
    CHECK(*std::min_element(early.begin(), early.end()) > 0.4 * early_mean);
    CHECK(*std::min_element(late.begin(), late.end()) > 0.4 * late_mean);
}

TEST_CASE("the high fly ladder ends standing still, repainting only for the clock",
          "[screensaver][highfly]") {
    CHECK(kHighflyLevels[kHighflyLevelCount - 1].still);

    TestFrame frame(400, 240, PixelFormat::RGB565);
    std::minstd_rand rng(3);
    HighFlySim sim;
    int32_t sod = 10 * 3600 + 15 * 60;
    sim.init(frame.target, rng, kHighflyLevelCount - 1, reading_at(sod));
    std::vector<DirtyRect> dirty;
    sim.step(250, frame.target, rng, reading_at(sod), dirty);
    for (int i = 0; i < 10; i++) {
        const std::vector<uint8_t> before = frame.bytes;
        sim.step(250, frame.target, rng, reading_at(sod), dirty);
        CHECK(dirty.empty());
        CHECK(helix::test::bytes_differing(frame.bytes, before) == 0);
    }
    const DirtyRect clock = sim.clock_layout().bounds;
    const DirtyRect padded{clock.x1 - 4, clock.y1 - 4, clock.x2 + 4, clock.y2 + 4};
    const std::vector<uint8_t> before = frame.bytes;
    sim.step(250, frame.target, rng, reading_at(sod + 60), dirty);
    REQUIRE_FALSE(dirty.empty());
    for (const DirtyRect& d : dirty) {
        CHECK(helix::test::contains(padded, d));
    }
    const auto d = diff_against(before, frame, dirty);
    CHECK(d.changed > 0);
    CHECK(d.uncovered == 0);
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

TEST_CASE_METHOD(LVGLTestFixture,
                 "the big high fly text shows the time, the countdown or how the print ended",
                 "[screensaver][highfly][clock]") {
    using helix::ui::clock_date_text;
    using helix::ui::clock_minute_text;
    using helix::ui::highfly_clock_lines;
    using Six = std::array<int, 6>;
    const Six time{1, 4, 2, 5, 0, 7};
    const char check(helix::ui::kGlyphCheck), cross(helix::ui::kGlyphCross),
        square(helix::ui::kGlyphSquare);
    struct Row {
        const char* name;
        ClockMode mode;
        bool has_countdown;
        int32_t countdown_s;
        Six numerals;
        std::string word;
        std::string symbol; ///< the word where states are not spelled out
    };
    const Row rows[] = {
        {"idle", ClockMode::CLOCK, false, 0, time, "", ""},
        {"progress", ClockMode::PROGRESS, false, 0, time, "", ""},
        {"countdown", ClockMode::COUNTDOWN, true, 3725, {-1, 1, 0, 2, 0, 5}, "", ""},
        {"ten hours", ClockMode::COUNTDOWN, true, 10 * 3600, {1, 0, 0, 0, 0, 0}, "", ""},
        // Over 99 hours the hours stop at 99; under a minute no hour shows its zero.
        {"over 99 h", ClockMode::COUNTDOWN, true, 999 * 3600, {9, 9, 5, 9, 5, 9}, "", ""},
        {"under 1 min", ClockMode::COUNTDOWN, true, 59, {-1, 0, 0, 0, 5, 9}, "", ""},
        {"paused", ClockMode::PAUSED, true, 59, {-1, 0, 0, 0, 5, 9}, "", ""},
        {"paused, no estimate", ClockMode::PAUSED, false, 0, time, "", ""},
        {"done", ClockMode::DONE, true, 59, time, "DONE", std::string(1, check)},
        {"failed", ClockMode::FAILED, true, 59, time, "FAIL", std::string(1, cross)},
        {"cancelled", ClockMode::CANCELLED, true, 59, time, "STOP", std::string(1, square)},
    };
    for (const Row& row : rows) {
        CAPTURE(row.name);
        ClockReading r = print_reading(row.mode, 40);
        // Numerals that show the time of day read it on a 24 hour clock.
        r.time = helix::ui::clock_time(14 * 3600 + 25 * 60 + 7, true);
        r.use_24h = true;
        r.has_countdown = row.has_countdown;
        r.countdown_s = row.countdown_s;
        CHECK(helix::ui::highfly_numerals(r) == row.numerals);
        CHECK(std::string(helix::ui::highfly_word(r)) == row.word);
        CHECK(row.word.size() <= helix::ui::kHighflyWordMax);
        r.spell_states = false;
        CHECK(std::string(helix::ui::highfly_word(r)) == row.symbol);
    }

    // Numerals that count down carry no AM/PM; numerals that show the time keep it.
    const ClockReading counting = print_reading(ClockMode::COUNTDOWN, 40);
    REQUIRE(counting.time.meridiem != helix::ui::ClockMeridiem::NONE);
    const auto lines = highfly_clock_lines(counting);
    CHECK(lines.first.rfind("ETA ", 0) == 0);
    CHECK(lines.second == clock_minute_text(14 * 60));
    CHECK(lines.meridiem.empty());
    const ClockReading held = print_reading(ClockMode::PAUSED, 40);
    const auto paused = highfly_clock_lines(held);
    CHECK(paused.first == helix::ui::clock_print_text(held).eta);
    CHECK(paused.second == clock_minute_text(14 * 60));
    CHECK(paused.meridiem.empty());
    for (const ClockMode m : {ClockMode::CLOCK, ClockMode::PROGRESS}) {
        CHECK_FALSE(highfly_clock_lines(print_reading(m, 40)).meridiem.empty());
    }
    // An ended print leaves the time of day and the weekday to the text block.
    for (const ClockMode m : {ClockMode::DONE, ClockMode::FAILED, ClockMode::CANCELLED}) {
        CAPTURE(static_cast<int>(m));
        const ClockReading ended = print_reading(m, 100);
        const auto after = highfly_clock_lines(ended);
        CHECK(after.first == clock_minute_text(14 * 60));
        CHECK(after.second == clock_date_text(ended.date).weekday);
        CHECK(after.meridiem.empty());
    }
}

TEST_CASE("the palette is today's sky without a print and warms with progress",
          "[screensaver][highfly][clock]") {
    using helix::ui::highfly_palette;
    using helix::ui::HighflyPalette;
    using helix::ui::kHighflyDay;
    const ClockReading idle = reading_at(10 * 3600);
    CHECK(highfly_palette(idle) == kHighflyDay);
    CHECK(highfly_palette(print_reading(ClockMode::PROGRESS, 0)) == kHighflyDay);
    const HighflyPalette p0 = highfly_palette(print_reading(ClockMode::COUNTDOWN, 0));
    const HighflyPalette p50 = highfly_palette(print_reading(ClockMode::COUNTDOWN, 50));
    const HighflyPalette p100 = highfly_palette(print_reading(ClockMode::COUNTDOWN, 100));
    for (const auto pick : {+[](const HighflyPalette& p) { return p.top; },
                            +[](const HighflyPalette& p) { return p.glow; }}) {
        CHECK(red_over_blue(pick(p0)) < red_over_blue(pick(p50)));
        CHECK(red_over_blue(pick(p50)) < red_over_blue(pick(p100)));
    }
    // Stepped, not per percent; a pause keeps the sky it reached.
    CHECK(highfly_palette(print_reading(ClockMode::COUNTDOWN, 54)) == p50);
    CHECK(highfly_palette(print_reading(ClockMode::PAUSED, 50)) == p50);
    const HighflyPalette done = highfly_palette(print_reading(ClockMode::DONE, 100));
    CHECK_FALSE(done == p100);
    for (const ClockMode m : {ClockMode::FAILED, ClockMode::CANCELLED}) {
        const HighflyPalette grey = highfly_palette(print_reading(m, 60));
        CHECK(saturation(grey.top) < saturation(kHighflyDay.top));
        CHECK(saturation(grey.glow) < saturation(kHighflyDay.glow) + 0.01f);
        CHECK(luminance(grey.glow) < luminance(kHighflyDay.glow));
    }
}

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

#if HELIX_ENABLE_SCREENSAVER
TEST_CASE_METHOD(LVGLTestFixture, "the high fly date and day name each fit their line on one row",
                 "[screensaver][highfly][clock]") {
    struct Size {
        int32_t w, h;
    };
    for (const bool use_24h : {false, true}) {
        ClockReading r = reading_at(9 * 3600 + 41 * 60, use_24h);
        r.date.year = 2026;
        r.date.month = 9;
        r.date.day = 30;
        r.date.weekday = 3;
        const helix::ui::ClockLines lines = helix::ui::highfly_clock_lines(r);
        REQUIRE(lines.meridiem.empty() == use_24h);
        for (const Size s :
             {Size{400, 240}, Size{480, 272}, Size{480, 320}, Size{800, 480}, Size{1024, 600}}) {
            CAPTURE(s.w, s.h, use_24h, lines.first, lines.second);
            const HighFlyClockLayout l = layout_highfly_clock(s.w, s.h, 0, 0);
            const lv_font_t* block = helix::ui::highfly_text_font(
                {{lines.first, l.date_line}, {lines.second, l.day_line}});
            const lv_font_t* meridiem =
                helix::ui::highfly_text_font({{lines.meridiem, l.meridiem}});
            REQUIRE(block != nullptr);
            REQUIRE(meridiem != nullptr);
            for (const auto& [text, box, font] :
                 {std::tuple{lines.first, l.date_line, block},
                  std::tuple{lines.second, l.day_line, block},
                  std::tuple{lines.meridiem, l.meridiem, meridiem}}) {
                CAPTURE(text);
                lv_point_t size{};
                lv_text_get_size(&size, text.c_str(), font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
                CHECK(size.x <= box.x2 - box.x1 + 1);
            }
            CHECK(l.date_line.y2 < l.day_line.y1);
            CHECK(l.bounds.y1 >= 0);
        }
    }
}
#endif

#if HELIX_ENABLE_SCREENSAVER
TEST_CASE_METHOD(XMLTestFixture,
                 "the high fly text block takes the largest face that fits every line even "
                 "between the breakpoint sizes",
                 "[screensaver][highfly][clock]") {
    const lv_font_t* f18 = lv_xml_get_font_silent(nullptr, "noto_sans_18");
    const lv_font_t* f20 = lv_xml_get_font_silent(nullptr, "noto_sans_20");
    const lv_font_t* f24 = lv_xml_get_font_silent(nullptr, "noto_sans_24");
    REQUIRE(f18 != nullptr);
    REQUIRE(f20 != nullptr);
    REQUIRE(f24 != nullptr);
    const int32_t h20 = theme_manager_get_font_height(f20);
    REQUIRE(theme_manager_get_font_height(f24) > h20);
    const std::string date = "November 28, 2026";
    const std::string day = "Saturday";
    const int32_t date_w20 = helix::ui::text_width(date.c_str(), f20);
    REQUIRE(helix::ui::text_width(date.c_str(), f18) < date_w20);

    // Lines exactly as tall as the 20 px face, with room across: the 20 px face, though no
    // breakpoint font is that size.
    DirtyRect date_box{0, 0, 399, h20 - 1};
    const DirtyRect day_box{0, h20, 399, 2 * h20 - 1};
    CHECK(helix::ui::highfly_text_font({{date, date_box}, {day, day_box}}) == f20);

    // The date one px too narrow for it: both lines step down together.
    date_box.x2 = date_w20 - 2;
    const lv_font_t* narrow = helix::ui::highfly_text_font({{date, date_box}, {day, day_box}});
    CHECK(theme_manager_get_font_height(narrow) < h20);
    CHECK(helix::ui::text_width(date.c_str(), narrow) <= date_w20 - 1);
    // The day name alone still takes the 20 px face in the same box.
    CHECK(helix::ui::highfly_text_font({{day, day_box}}) == f20);
}
#endif
