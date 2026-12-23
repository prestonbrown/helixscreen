// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_cost_model.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_canvas.h"
#include "screensaver_fireflies.h"
#include "screensaver_fireflies_sim.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_registry.h"
#include "screensaver_stroke_digits.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <random>
#include <set>
#include <string>
#include <type_traits>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::diff_against;
using helix::test::FrameDiff;
using helix::test::hms;
using helix::test::lit_pixels;
using helix::test::non_opaque_pixels;
using helix::test::print_reading_for;
using helix::test::reading_at;
using helix::test::TestFrame;
using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::FirefliesSim;
using helix::ui::kFirefliesLevelCount;
using helix::ui::kFirefliesLevels;
using helix::ui::kFirefliesMaxBaits;
using helix::ui::PixelFormat;
using helix::ui::Rgb;
using helix::ui::SaverVec3;

namespace {

constexpr uint32_t W = 320;
constexpr uint32_t H = 200;
constexpr uint32_t kFrameMs = 33;
/// Motion depends on the canvas's shape alone, so motion cases draw into W x H scaled down.
constexpr uint32_t kMotionW = 32;
constexpr uint32_t kMotionH = 20;
/// Motion is the same at every rung, and the bottom one draws the fewest flies, so long motion
/// runs step there.
constexpr size_t kMotionLevel = kFirefliesLevelCount - 1;

/// A sim and its frame, reading `reading` (no print unless a case sets one).
struct Swarm : helix::test::SimRun<FirefliesSim> {
    Swarm(uint32_t seed, size_t level = 0, PixelFormat format = PixelFormat::XRGB8888,
          uint32_t w = kMotionW, uint32_t h = kMotionH,
          const ClockReading& print = reading_at(hms(10, 8, 30)))
        : SimRun(seed, w, h, format), reading(print) {
        init(level, reading);
    }

    void step(uint32_t dt_ms = kFrameMs) {
        SimRun::step(dt_ms, reading);
    }

    ClockReading reading;

    /// Steps `frame_ms` frames until `ms` have passed.
    void run_for(uint32_t ms, uint32_t frame_ms = kFrameMs) {
        for (uint32_t t = 0; t < ms; t += frame_ms) {
            step(frame_ms);
        }
    }
};

bool same_vec(const SaverVec3& a, const SaverVec3& b) {
    return screensaver_same_bits(a.x, b.x) && screensaver_same_bits(a.y, b.y) &&
           screensaver_same_bits(a.z, b.z);
}

/// True when every bait and fly of the two sims sits at the same bits.
bool same_positions(const FirefliesSim& a, const FirefliesSim& b) {
    if (a.flies().size() != b.flies().size() || a.baits().size() != b.baits().size()) {
        return false;
    }
    for (size_t i = 0; i < a.flies().size(); i++) {
        if (!same_vec(a.flies()[i].pos, b.flies()[i].pos)) {
            return false;
        }
    }
    for (size_t i = 0; i < a.baits().size(); i++) {
        if (a.baits()[i].alive != b.baits()[i].alive ||
            !same_vec(a.baits()[i].pos, b.baits()[i].pos)) {
            return false;
        }
    }
    return true;
}

} // namespace

// FirefliesSim

TEST_CASE("fireflies fly the same at 16 ms and 48 ms frames and across a level change",
          "[screensaver][fireflies_sim]") {
    // b draws at full size, so the match also holds motion apart from the canvas size.
    Swarm a(11);
    Swarm b(11, 0, PixelFormat::XRGB8888, W, H);
    Swarm c(11);
    a.run_for(4800, 16);
    b.run_for(4800, 48);
    c.run_for(1920, 48);
    c.sim.request_level(helix::ui::kFirefliesLevelCount - 1);
    c.run_for(2880, 48);
    REQUIRE(c.sim.level() == helix::ui::kFirefliesLevelCount - 1);
    REQUIRE(a.sim.elapsed_ms() == 4800);
    REQUIRE(b.sim.elapsed_ms() == 4800);
    REQUIRE(c.sim.elapsed_ms() == 4800);
    CHECK(same_positions(a.sim, b.sim));
    CHECK(same_positions(a.sim, c.sim));
    // The flies did move, so matching positions mean matching motion.
    Swarm still(11);
    CHECK_FALSE(same_positions(a.sim, still.sim));
}

TEST_CASE("a stall advances the swarm a capped step", "[screensaver][fireflies_sim]") {
    Swarm s(15);
    s.step(5000);
    CHECK(s.sim.elapsed_ms() == 500);
}

namespace {

using helix::ui::FirefliesMode;

std::vector<uint8_t> fly_baits(const FirefliesSim& sim) {
    std::vector<uint8_t> out;
    for (const FirefliesSim::Fly& f : sim.flies()) {
        out.push_back(f.bait);
    }
    return out;
}

bool every_fly_chases_a_live_bait(const FirefliesSim& sim) {
    return std::all_of(sim.flies().begin(), sim.flies().end(), [&](const FirefliesSim::Fly& f) {
        return f.bait < sim.baits().size() && sim.baits()[f.bait].alive;
    });
}

} // namespace

// [slow]: many simulated frames.
TEST_CASE("ten minutes of fireflies runs every mode and never orphans a fly",
          "[screensaver][fireflies_sim][slow]") {
    Swarm s(31, kMotionLevel, PixelFormat::XRGB8888, 20, 12);
    helix::test::SampleChecks samples;
    for (uint32_t t = 0; t < 600000; t += 100) {
        s.step(100);
        SAMPLE_REQUIRE(samples, s.sim.baits_alive() >= 2, t);
        SAMPLE_REQUIRE(samples, s.sim.baits_alive() <= 5, t);
        SAMPLE_REQUIRE(samples, every_fly_chases_a_live_bait(s.sim), t);
    }
    samples.done(3 * (600000 / 100));
    for (const FirefliesMode m :
         {FirefliesMode::STOP, FirefliesMode::LOOP, FirefliesMode::GLOW, FirefliesMode::HYPERSPEED,
          FirefliesMode::SPLIT, FirefliesMode::MERGE, FirefliesMode::WIND_GUST}) {
        CAPTURE(static_cast<int>(m));
        CHECK(s.sim.modes_begun(m) >= 1);
    }
    CHECK(s.sim.modes_begun(FirefliesMode::NORMAL) == 0);
}

TEST_CASE("a split at five baits and a merge at two are refused", "[screensaver][fireflies_sim]") {
    Swarm s(32);
    for (int k = 0; k < 5 && s.sim.baits_alive() < kFirefliesMaxBaits; k++) {
        REQUIRE(s.sim.begin_mode(FirefliesMode::SPLIT, 0, s.rng));
    }
    REQUIRE(s.sim.baits_alive() == kFirefliesMaxBaits);
    const std::vector<uint8_t> at_five = fly_baits(s.sim);
    const uint32_t splits = s.sim.modes_begun(FirefliesMode::SPLIT);
    CHECK_FALSE(s.sim.begin_mode(FirefliesMode::SPLIT, 0, s.rng));
    CHECK(s.sim.baits_alive() == kFirefliesMaxBaits);
    CHECK(fly_baits(s.sim) == at_five);
    CHECK(s.sim.modes_begun(FirefliesMode::SPLIT) == splits);

    for (int k = 0; k < 5 && s.sim.baits_alive() > helix::ui::kFirefliesMinBaits; k++) {
        REQUIRE(s.sim.begin_mode(FirefliesMode::MERGE, 0, s.rng));
        REQUIRE(every_fly_chases_a_live_bait(s.sim));
    }
    REQUIRE(s.sim.baits_alive() == helix::ui::kFirefliesMinBaits);
    const std::vector<uint8_t> at_two = fly_baits(s.sim);
    CHECK_FALSE(s.sim.begin_mode(FirefliesMode::MERGE, 0, s.rng));
    CHECK(s.sim.baits_alive() == helix::ui::kFirefliesMinBaits);
    CHECK(fly_baits(s.sim) == at_two);
}

namespace {

/// Sum of every channel of every pixel of `frame`.
uint64_t light_sum(const TestFrame& frame) {
    const helix::ui::PixelWriter writer(frame.target);
    uint64_t sum = 0;
    for (int32_t y = 0; y < static_cast<int32_t>(frame.target.h); y++) {
        for (int32_t x = 0; x < static_cast<int32_t>(frame.target.w); x++) {
            const Rgb c = writer.get(x, y);
            sum += static_cast<uint64_t>(c.r) + c.g + c.b;
        }
    }
    return sum;
}

} // namespace

// [slow]: many simulated frames.
TEST_CASE("every changed fireflies pixel lies in a dirty box",
          "[screensaver][fireflies_sim][slow]") {
    for (const PixelFormat format : {PixelFormat::XRGB8888, PixelFormat::RGB565}) {
        for (const size_t level : {size_t{0}, helix::ui::kFirefliesLevelCount - 1}) {
            CAPTURE(static_cast<int>(format), level);
            Swarm s(41, level, format, W, H);
            bool changed_any = false;
            // Split first unless every slot is taken; the other change follows.
            const bool split_first = s.sim.baits_alive() < kFirefliesMaxBaits;
            bool split = false;
            bool merged = false;
            size_t over_areas = 0;
            size_t uncovered = 0;
            int first_over = -1;
            int first_uncovered = -1;
            for (int frame = 0; frame < 300; frame++) {
                if (frame == (split_first ? 100 : 200)) {
                    split = s.sim.begin_mode(FirefliesMode::SPLIT, 0, s.rng);
                }
                if (frame == (split_first ? 200 : 100)) {
                    merged = s.sim.begin_mode(FirefliesMode::MERGE, 0, s.rng);
                }
                // GLOW draws halos; a level change drops flies whose last tiles must clear.
                if (frame == 50) {
                    REQUIRE(s.sim.begin_mode(FirefliesMode::GLOW, 3000, s.rng));
                }
                if (frame == 150) {
                    s.sim.request_level(level == 0 ? helix::ui::kFirefliesLevelCount - 1 : 0);
                }
                const std::vector<uint8_t> before = s.frame.snapshot();
                s.step();
                const FrameDiff diff = diff_against(before, s.frame, s.dirty);
                changed_any = changed_any || diff.changed > 0;
                if (s.dirty.size() > helix::ui::kFirefliesMaxDirtyAreas) {
                    over_areas++;
                    first_over = first_over < 0 ? frame : first_over;
                }
                if (diff.uncovered > 0) {
                    uncovered += diff.uncovered;
                    first_uncovered = first_uncovered < 0 ? frame : first_uncovered;
                }
            }
            INFO("first frame over the dirty area cap " << first_over
                                                        << ", first frame with an "
                                                           "uncovered pixel "
                                                        << first_uncovered);
            REQUIRE(over_areas == 0);
            REQUIRE(uncovered == 0);
            CHECK(split);
            CHECK(merged);
            CHECK(changed_any);
        }
    }
}

TEST_CASE("fireflies draw only light on black, and never past a row",
          "[screensaver][fireflies_sim]") {
    constexpr uint8_t kUntouched = 0xAA;
    constexpr uint32_t OW = 321;
    constexpr uint32_t kOh = 203;
    for (const PixelFormat format : {PixelFormat::XRGB8888, PixelFormat::RGB565}) {
        CAPTURE(static_cast<int>(format));
        // Every byte starts untouched, a guard row lies below the frame, and the canvas hands a
        // saver a black frame.
        TestFrame frame(OW, kOh, format, 7, kUntouched, kUntouched);
        helix::ui::PixelWriter(frame.target).fill({0, 0, 0});
        std::minstd_rand rng(43);
        FirefliesSim sim;
        std::vector<DirtyRect> dirty;
        const ClockReading clock = reading_at(hms(10, 8, 30));
        sim.init(frame.target, rng, 0, clock);
        for (int i = 0; i < 150; i++) {
            sim.step(kFrameMs, frame.target, rng, clock, dirty);
        }
        CHECK(frame.padding_intact());
        if (format == PixelFormat::XRGB8888) {
            CHECK(non_opaque_pixels(frame.target) == 0);
        }
        CHECK(lit_pixels(frame.target) > 0);
    }
}

TEST_CASE("a fireflies level change applies at the next frame and frames allocate nothing",
          "[screensaver][fireflies_sim]") {
    Swarm s(51);
    const size_t at_init = s.sim.heap_bytes();
    REQUIRE(at_init > 0);
    for (size_t level = 0; level <= kFirefliesLevelCount; level++) {
        CAPTURE(level);
        s.sim.request_level(level);
        s.step();
        CHECK(s.sim.level() == std::min(level, kFirefliesLevelCount - 1));
        for (int i = 0; i < 20; i++) {
            s.step();
            REQUIRE(s.sim.heap_bytes() == at_init);
        }
    }
}

namespace {

/// What a level's frames cost a board, per the K1C model, scaled to the level's frame period.
double fireflies_cost(size_t level) {
    Swarm s(53, level, PixelFormat::RGB565, 800, 480);
    const uint32_t period = kFirefliesLevels[level].period_ms;
    helix::test::SaverLoad load;
    constexpr int kFrames = 240;
    for (int i = 0; i < kFrames; i++) {
        s.step(period);
        load.add_frame(s.dirty);
    }
    load.average_over(kFrames);
    return load.cost() * 33.0 / static_cast<double>(period);
}

} // namespace

// The model prices only the redraw LVGL does for the dirty areas, not the sim's own drawing into
// the canvas, so it understates fireflies; the device gate is the real measure.
// [slow]: many simulated frames.
TEST_CASE("the fireflies bottom rung's redraw fits a 1-core board's budget",
          "[screensaver][fireflies_sim][slow]") {
    const double bottom = fireflies_cost(kFirefliesLevelCount - 1);
    const double top = fireflies_cost(0);
    CAPTURE(bottom, top);
    CHECK(bottom < helix::test::budget_pct(1));
    CHECK(top > bottom);
}

// FirefliesSim: the print

namespace {

constexpr uint32_t kTextW = 800;
constexpr uint32_t kTextH = 480;
/// Flies the cheapest rung draws.
constexpr size_t kFewestDrawn = kFirefliesLevels[kFirefliesLevelCount - 1].max_flies;

/// Which character of `text`, laid out on a kTextW x kTextH frame where the sim lays it out, has
/// a covered pixel within 3 px of (px, py); text.size() for none. Stroke glyphs are measured from
/// their own centre lines.
size_t char_under(const std::string& text, float px, float py) {
    using helix::ui::kFirefliesTextStroke;
    const helix::ui::FirefliesTextLayout lay =
        helix::ui::fireflies_text_layout(kTextW, kTextH, text.size());
    const float half = kFirefliesTextStroke / 2.0f;
    for (size_t i = 0; i < text.size(); i++) {
        const float gx =
            (px - lay.x0 - static_cast<float>(i) * lay.advance_px) / lay.unit_px - half;
        const float gy = (py - lay.y0) / lay.unit_px - half;
        const float d = helix::ui::stroke_glyph_distance(text[i], gx, gy);
        if (std::max(0.0f, d - half) * lay.unit_px <= 3.0f) {
            return i;
        }
    }
    return text.size();
}

/// Per character of `text`, how many of the first `count` flies sit on screen within 3 px of it.
std::vector<size_t> flies_per_char(const FirefliesSim& sim, const std::string& text, size_t count) {
    const float focal = static_cast<float>(kTextH) / 2.0f * 100.0f / 40.0f;
    std::vector<size_t> per_char(text.size() + 1, 0);
    for (size_t i = 0; i < std::min(count, sim.flies().size()); i++) {
        const SaverVec3 p = sim.flies()[i].pos;
        const float k = focal / (p.z + 100.0f);
        per_char[char_under(text, static_cast<float>(kTextW) / 2.0f + p.x * k,
                            static_cast<float>(kTextH) / 2.0f + p.y * k)]++;
    }
    per_char.pop_back();
    return per_char;
}

/// Share of the first `count` flies whose bodies sit on screen within 3 px of `text`.
double share_on_text(const FirefliesSim& sim, const std::string& text, size_t count) {
    count = std::min(count, sim.flies().size());
    size_t on = 0;
    for (const size_t n : flies_per_char(sim, text, count)) {
        on += n;
    }
    return static_cast<double>(on) / static_cast<double>(count);
}

Swarm printing_swarm(uint32_t seed, const ClockReading& print) {
    return Swarm(seed, kMotionLevel, PixelFormat::XRGB8888, kTextW, kTextH, print);
}

} // namespace

// [slow]: many simulated frames.
TEST_CASE("the swarm gathers into the percent every minute of a print",
          "[screensaver][fireflies_sim][slow]") {
    const helix::ui::FirefliesTextLayout lay = helix::ui::fireflies_text_layout(kTextW, kTextH, 3);
    const float span = static_cast<float>(kTextW) - 2.0f * lay.x0;
    CHECK(span >= 0.65f * static_cast<float>(kTextW));
    CHECK(span <= 0.72f * static_cast<float>(kTextW));

    Swarm s = printing_swarm(61, print_reading_for(ClockMode::COUNTDOWN, 63));
    s.run_for(5000);
    REQUIRE(s.sim.gathering());
    CHECK(std::string(s.sim.gather_text()) == "63%");
    CHECK(share_on_text(s.sim, "63%", kFewestDrawn) >= 0.7);
    CHECK(share_on_text(s.sim, "63%", s.sim.flies().size()) >= 0.7);
    // The few flies the cheapest rung draws spread over every character, so the text reads.
    for (const size_t n : flies_per_char(s.sim, "63%", kFewestDrawn)) {
        CHECK(n >= kFewestDrawn / 6);
    }

    // Released after six seconds, back with the baits.
    s.run_for(10000);
    CHECK_FALSE(s.sim.gathering());
    CHECK(share_on_text(s.sim, "63%", s.sim.flies().size()) < 0.4);

    // The next minute's gather spells the percent the print has reached by then.
    s.reading = print_reading_for(ClockMode::COUNTDOWN, 64);
    s.run_for(50000);
    REQUIRE(s.sim.elapsed_ms() >= 64000);
    REQUIRE(s.sim.gathering());
    CHECK(std::string(s.sim.gather_text()) == "64%");
    CHECK(share_on_text(s.sim, "64%", kFewestDrawn) >= 0.7);
}

// [slow]: many simulated frames.
TEST_CASE("a finished print holds DONE, or a check mark outside English",
          "[screensaver][fireflies_sim][slow]") {
    Swarm s = printing_swarm(62, print_reading_for(ClockMode::COUNTDOWN, 97));
    s.run_for(20000);
    REQUIRE_FALSE(s.sim.gathering());
    s.reading = print_reading_for(ClockMode::DONE, 100);
    s.run_for(5000);
    REQUIRE(s.sim.gathering());
    CHECK(std::string(s.sim.gather_text()) == "DONE");
    CHECK(share_on_text(s.sim, "DONE", kFewestDrawn) >= 0.7);
    // Held well past a gather's six seconds and past the next minute.
    s.run_for(120000);
    REQUIRE(s.sim.gathering());
    CHECK(share_on_text(s.sim, "DONE", kFewestDrawn) >= 0.7);

    // Glowing: the same positions without the finished print draw much dimmer.
    s.step(0);
    const uint64_t done_light = light_sum(s.frame);
    s.reading = reading_at(hms(10, 8, 30));
    s.step(0);
    const uint64_t clock_light = light_sum(s.frame);
    REQUIRE(clock_light > 0);
    CHECK(static_cast<double>(done_light) >= 1.3 * static_cast<double>(clock_light));

    const std::string check(1, helix::ui::kGlyphCheck);
    s.reading = print_reading_for(ClockMode::DONE, 100);
    s.reading.spell_states = false;
    s.run_for(5000);
    REQUIRE(s.sim.gathering());
    CHECK(std::string(s.sim.gather_text()) == check);
    CHECK(share_on_text(s.sim, check, kFewestDrawn) >= 0.7);
    // One glyph, not four: the swarm keeps to the middle glyph box, where "DONE" spans 70%.
    const helix::ui::FirefliesTextLayout lay = helix::ui::fireflies_text_layout(kTextW, kTextH, 1);
    const float focal = static_cast<float>(kTextH) / 2.0f * 100.0f / 40.0f;
    size_t inside = 0;
    for (size_t i = 0; i < kFewestDrawn; i++) {
        const SaverVec3 p = s.sim.flies()[i].pos;
        const float px = static_cast<float>(kTextW) / 2.0f + p.x * focal / (p.z + 100.0f);
        inside += std::fabs(px - static_cast<float>(kTextW) / 2.0f) <=
                          static_cast<float>(kTextW) / 2.0f - lay.x0 + 3.0f
                      ? 1
                      : 0;
    }
    CHECK(static_cast<double>(inside) >= 0.9 * static_cast<double>(kFewestDrawn));

    // A saver started after the print ended opens on DONE, not on a swarm flying in.
    Swarm late = printing_swarm(63, print_reading_for(ClockMode::DONE, 100));
    CHECK(late.sim.gathering());
    CHECK(share_on_text(late.sim, "DONE", late.sim.flies().size()) >= 0.9);
}

TEST_CASE("a failed print turns the swarm red and scatters it", "[screensaver][fireflies_sim]") {
    for (const ClockMode end : {ClockMode::FAILED, ClockMode::CANCELLED}) {
        CAPTURE(static_cast<int>(end));
        Swarm s = printing_swarm(65, print_reading_for(ClockMode::COUNTDOWN, 40));
        s.run_for(4000);
        REQUIRE(s.sim.gathering());
        std::vector<SaverVec3> waypoints;
        for (const FirefliesSim::Bait& b : s.sim.baits()) {
            waypoints.push_back(b.target);
        }
        s.reading = print_reading_for(end, 40);
        s.step(0);
        CHECK_FALSE(s.sim.gathering());
        for (size_t i = 0; i < waypoints.size(); i++) {
            if (s.sim.baits()[i].alive) {
                CHECK_FALSE(same_vec(s.sim.baits()[i].target, waypoints[i]));
            }
        }
        s.run_for(3000);
        CHECK(share_on_text(s.sim, "40%", s.sim.flies().size()) < 0.4);
        const helix::ui::PixelWriter writer(s.frame.target);
        size_t lit = 0;
        size_t red = 0;
        for (int32_t y = 0; y < static_cast<int32_t>(kTextH); y++) {
            for (int32_t x = 0; x < static_cast<int32_t>(kTextW); x++) {
                const Rgb c = writer.get(x, y);
                if ((c.r | c.g | c.b) == 0) {
                    continue;
                }
                lit++;
                red += c.r >= c.g && c.r >= c.b ? 1 : 0;
            }
        }
        REQUIRE(lit > 0);
        CHECK(red == lit);
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
