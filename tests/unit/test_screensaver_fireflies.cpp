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
using helix::ui::FirefliesScreensaver;
using helix::ui::FirefliesSim;
using helix::ui::FrameTarget;
using helix::ui::kFirefliesLevelCount;
using helix::ui::kFirefliesLevels;
using helix::ui::kFirefliesMaxBaits;
using helix::ui::length;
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

/// A sim and its frame.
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

// ============================================================================
// FirefliesSim
// ============================================================================

TEST_CASE("a fireflies population has 2 to 5 baits and 100 to 175 flies, each chasing a live bait",
          "[screensaver][fireflies_sim]") {
    helix::test::SampleChecks samples;
    std::set<size_t> bait_counts;
    std::set<size_t> fly_counts;
    const float half_w = 40.0f * static_cast<float>(W) / static_cast<float>(H);
    for (uint32_t seed = 1; seed <= 200; seed++) {
        Swarm s(seed);
        const FirefliesSim& sim = s.sim;
        SAMPLE_REQUIRE(samples, sim.baits_alive() >= 2, seed);
        SAMPLE_REQUIRE(samples, sim.baits_alive() <= 5, seed);
        SAMPLE_REQUIRE(samples, sim.flies().size() >= 100, seed);
        SAMPLE_REQUIRE(samples, sim.flies().size() <= 175, seed);
        bait_counts.insert(sim.baits_alive());
        fly_counts.insert(sim.flies().size());
        for (const FirefliesSim::Fly& f : sim.flies()) {
            SAMPLE_REQUIRE(samples, f.bait < sim.baits().size(), seed);
            SAMPLE_REQUIRE(samples, sim.baits()[f.bait].alive, seed);
            SAMPLE_REQUIRE(samples, f.pace >= 0.75f, seed);
            SAMPLE_REQUIRE(samples, f.pace <= 1.0f, seed);
        }
        for (const FirefliesSim::Bait& b : sim.baits()) {
            if (!b.alive) {
                continue;
            }
            SAMPLE_REQUIRE(samples, std::fabs(b.pos.x) <= half_w, seed);
            SAMPLE_REQUIRE(samples, std::fabs(b.pos.y) <= 40.0f, seed);
            SAMPLE_REQUIRE(samples, std::fabs(b.pos.z) <= 25.0f, seed);
        }
    }
    CHECK(bait_counts.count(2) == 1);
    CHECK(bait_counts.count(5) == 1);
    CHECK(fly_counts.size() >= 60);
}

TEST_CASE("a cleared fireflies sim holds nothing", "[screensaver][fireflies_sim]") {
    Swarm s(3);
    CHECK(s.sim.heap_bytes() > 0);
    // Two swarms of different sizes give the bytes each fly costs, its gather place included;
    // what no fly accounts for holds the baits, the tiles and a glyph grid per text character.
    uint32_t seed = 4;
    while (Swarm(seed).sim.flies().size() == s.sim.flies().size()) {
        seed++;
    }
    Swarm other(seed);
    const auto fly_count = static_cast<int64_t>(s.sim.flies().size());
    const auto per_fly =
        (static_cast<int64_t>(s.sim.heap_bytes()) - static_cast<int64_t>(other.sim.heap_bytes())) /
        (fly_count - static_cast<int64_t>(other.sim.flies().size()));
    using Fly = std::decay_t<decltype(s.sim.flies()[0])>;
    CHECK(per_fly == static_cast<int64_t>(sizeof(Fly) + sizeof(SaverVec3) +
                                          helix::ui::kFirefliesTailPoints * 3 * sizeof(int16_t)));
    const int64_t tile = helix::ui::kFirefliesTilePx;
    const int64_t tiles = (kMotionW + tile - 1) / tile * ((kMotionH + tile - 1) / tile);
    using Bait = std::decay_t<decltype(s.sim.baits()[0])>;
    const int64_t unaccounted = static_cast<int64_t>(s.sim.heap_bytes()) - fly_count * per_fly -
                                static_cast<int64_t>(kFirefliesMaxBaits * sizeof(Bait)) - 2 * tiles;
    CHECK(unaccounted >=
          static_cast<int64_t>(helix::ui::kFirefliesTextMaxChars * 16 * 16 * sizeof(uint16_t)));
    CHECK(s.sim.baits().size() == kFirefliesMaxBaits);
    s.sim.clear();
    CHECK(s.sim.heap_bytes() == 0);
}

TEST_CASE("fireflies move identically at 16 ms and 48 ms frames", "[screensaver][fireflies_sim]") {
    // b draws at full size, so the match also holds motion apart from the canvas size.
    Swarm a(11);
    Swarm b(11, 0, PixelFormat::XRGB8888, W, H);
    for (int i = 0; i < 300; i++) {
        a.step(16);
    }
    for (int i = 0; i < 100; i++) {
        b.step(48);
    }
    REQUIRE(a.sim.elapsed_ms() == 4800);
    REQUIRE(b.sim.elapsed_ms() == 4800);
    CHECK(same_positions(a.sim, b.sim));
    // The flies did move, so matching positions mean matching motion.
    Swarm still(11);
    CHECK_FALSE(same_positions(a.sim, still.sim));
}

TEST_CASE("a fireflies level change leaves the motion untouched", "[screensaver][fireflies_sim]") {
    Swarm a(12);
    Swarm b(12);
    a.run_for(2000);
    b.run_for(2000);
    b.sim.request_level(helix::ui::kFirefliesLevelCount - 1);
    a.run_for(4000);
    b.run_for(4000);
    REQUIRE(b.sim.level() == helix::ui::kFirefliesLevelCount - 1);
    CHECK(a.sim.elapsed_ms() == b.sim.elapsed_ms());
    CHECK(same_positions(a.sim, b.sim));
}

namespace {

float mean_distance_to_bait(const FirefliesSim& sim) {
    double sum = 0;
    for (const FirefliesSim::Fly& f : sim.flies()) {
        sum += length(f.pos - sim.baits()[f.bait].pos);
    }
    return static_cast<float>(sum / static_cast<double>(sim.flies().size()));
}

} // namespace

TEST_CASE("flies close in on a stopped bait", "[screensaver][fireflies_sim]") {
    Swarm s(13);
    REQUIRE(s.sim.begin_mode(helix::ui::FirefliesMode::STOP, 10000, s.rng));
    const float start_mean = mean_distance_to_bait(s.sim);
    REQUIRE(start_mean > 30.0f);
    s.run_for(8000);
    REQUIRE(s.sim.mode() == helix::ui::FirefliesMode::STOP);
    const float end_mean = mean_distance_to_bait(s.sim);
    CHECK(end_mean <= 25.0f);
    CHECK(end_mean <= 0.5f * start_mean);
}

TEST_CASE("baits and flies keep to their top speeds", "[screensaver][fireflies_sim]") {
    using helix::ui::kFirefliesBaitSpeed;
    using helix::ui::kFirefliesFlySpeed;
    Swarm s(14, kMotionLevel);
    const float half_w = 40.0f * static_cast<float>(W) / static_cast<float>(H);
    float fastest_fly = 0.0f;
    // Samples outside a limit over the whole run, and the step of the first. Each is
    // the original bound negated, so a NaN counts as a violation. One assertion per
    // limit at the end keeps a million-sample sweep out of the --success report.
    struct Violations {
        int count = 0;
        int first_step = -1;
        void take(bool within, int i) {
            if (!within) {
                count++;
                first_step = first_step < 0 ? i : first_step;
            }
        }
    };
    Violations bait_speed, bait_box, fly_speed;
    for (int i = 0; i < 6000; i++) {
        s.step(helix::ui::kFirefliesStepMs);
        const float mult = s.sim.mode() == helix::ui::FirefliesMode::HYPERSPEED ? 3.0f : 1.0f;
        for (const FirefliesSim::Bait& b : s.sim.baits()) {
            if (!b.alive) {
                continue;
            }
            bait_speed.take(length(b.vel) <= kFirefliesBaitSpeed * mult + 1e-3f, i);
            bait_box.take(std::fabs(b.pos.x) <= half_w + 1.0f &&
                              std::fabs(b.pos.y) <= 40.0f + 1.0f &&
                              std::fabs(b.pos.z) <= 25.0f + 1.0f,
                          i);
        }
        for (const FirefliesSim::Fly& f : s.sim.flies()) {
            const float speed = length(f.vel);
            fly_speed.take(speed <= kFirefliesFlySpeed * f.pace * mult + 1e-3f, i);
            fastest_fly = std::max(fastest_fly, speed);
        }
    }
    CAPTURE(bait_speed.first_step, bait_box.first_step, fly_speed.first_step);
    REQUIRE(bait_speed.count == 0);
    REQUIRE(bait_box.count == 0);
    REQUIRE(fly_speed.count == 0);
    // The flies reached their top speeds, so the cap is what held them.
    CHECK(fastest_fly > 0.7f * kFirefliesFlySpeed);
}

TEST_CASE("a stall advances the swarm a capped step", "[screensaver][fireflies_sim]") {
    Swarm s(15);
    s.step(5000);
    CHECK(s.sim.elapsed_ms() == 500);
}

namespace {

/// `deg` wrapped into [-180, 180).
float wrap180(float deg) {
    float d = std::fmod(deg + 180.0f, 360.0f);
    if (d < 0.0f) {
        d += 360.0f;
    }
    return d - 180.0f;
}

} // namespace

TEST_CASE("each swarm's hue turns 15 degrees a second", "[screensaver][fireflies_sim]") {
    Swarm s(21);
    std::vector<float> before;
    for (const FirefliesSim::Bait& b : s.sim.baits()) {
        before.push_back(b.hue_deg);
    }
    s.run_for(2000, 10);
    REQUIRE(s.sim.elapsed_ms() == 2000);
    for (size_t i = 0; i < s.sim.baits().size(); i++) {
        const FirefliesSim::Bait& b = s.sim.baits()[i];
        if (!b.alive) {
            continue;
        }
        CAPTURE(i, before[i], b.hue_deg);
        CHECK(b.hue_deg >= 0.0f);
        CHECK(b.hue_deg < 360.0f);
        CHECK(std::fabs(wrap180(b.hue_deg - before[i] - 30.0f)) < 0.01f);
    }
}

TEST_CASE("a fly's hue swings 20 degrees either way with its speed",
          "[screensaver][fireflies_sim]") {
    Swarm s(23);
    s.run_for(3000);
    float lowest = 0.0f;
    float highest = 0.0f;
    for (size_t i = 0; i < s.sim.flies().size(); i++) {
        const FirefliesSim::Fly& f = s.sim.flies()[i];
        const float offset = wrap180(s.sim.fly_hue_deg(i) - s.sim.baits()[f.bait].hue_deg);
        const float expected =
            -20.0f + 40.0f * std::min(1.0f, length(f.vel) / helix::ui::kFirefliesFlySpeed);
        CAPTURE(i, offset, expected);
        REQUIRE(s.sim.fly_hue_deg(i) >= 0.0f);
        REQUIRE(s.sim.fly_hue_deg(i) < 360.0f);
        CHECK(std::fabs(offset - expected) < 0.01f);
        lowest = std::min(lowest, offset);
        highest = std::max(highest, offset);
    }
    CHECK(lowest < -5.0f);
    CHECK(highest > 5.0f);
}

TEST_CASE("a fly's tail grows to 2.25 s of history and stops there",
          "[screensaver][fireflies_sim]") {
    Swarm s(24, kMotionLevel);
    const auto all_ages_in = [&](uint32_t lo, uint32_t hi) {
        return s.sim.tail_age_ms() >= lo && s.sim.tail_age_ms() < hi;
    };
    CHECK(all_ages_in(0, 1));
    s.run_for(1000, 10);
    CHECK(all_ages_in(1000, 1001));
    s.run_for(4000, 10);
    REQUIRE(s.sim.elapsed_ms() == 5000);
    CHECK(all_ages_in(2250, 2300));
    s.run_for(40, 10);
    CHECK(all_ages_in(2250, 2300));
    CHECK(s.sim.tail_age_ms() == 2290);
    s.run_for(24960, 10);
    REQUIRE(s.sim.elapsed_ms() == 30000);
    CHECK(all_ages_in(2250, 2300));
}

TEST_CASE("a tail is widest and brightest in its middle and dims toward its old end",
          "[screensaver][fireflies_sim]") {
    using helix::ui::fireflies_tail_brightness;
    using helix::ui::fireflies_tail_width;
    const auto b = fireflies_tail_brightness;
    CHECK(b(0.0f) == 0.0f);
    CHECK(std::fabs(b(1.0f)) < 1e-6f);
    CHECK(b(0.5f) > b(0.1f));
    CHECK(b(0.5f) > b(0.9f));
    CHECK(b(0.9f) < b(0.1f));
    CHECK(b(-0.1f) == 0.0f);
    CHECK(b(1.1f) == 0.0f);
    CHECK(fireflies_tail_width(0.5f, 3.0f) == 3);
    CHECK(fireflies_tail_width(0.0f, 3.0f) == 1);
    CHECK(fireflies_tail_width(0.5f, 1.0f) == 1);
    CHECK(fireflies_tail_width(0.25f, 5.0f) == 4);
}

TEST_CASE("the wind takes a new heading every 4 to 8 tail lengths",
          "[screensaver][fireflies_sim]") {
    Swarm s(22, kMotionLevel);
    std::vector<uint64_t> changes;
    uint32_t seen = 0;
    float strongest_calm = 0.0f;
    double total = 0.0;
    int samples = 0;
    for (uint32_t t = 0; t < 200000; t += 100) {
        s.step(100);
        if (s.sim.wind_changes() != seen) {
            REQUIRE(s.sim.wind_changes() == seen + 1);
            seen = s.sim.wind_changes();
            changes.push_back(s.sim.last_wind_change_ms());
        }
        if (s.sim.mode() != helix::ui::FirefliesMode::WIND_GUST) {
            strongest_calm = std::max(strongest_calm, length(s.sim.wind()));
        }
        total += length(s.sim.wind());
        samples++;
    }
    REQUIRE(s.sim.wind_changes() >= 10);
    CHECK(changes[0] >= 9000);
    CHECK(changes[0] <= 18000);
    for (size_t i = 1; i < changes.size(); i++) {
        CAPTURE(i);
        CHECK(changes[i] - changes[i - 1] >= 9000);
        CHECK(changes[i] - changes[i - 1] <= 18000);
    }
    CHECK(strongest_calm <= 6.0f + 1e-3f);
    // Blowing at all: the tails bend.
    CHECK(total / samples > 1.5);
}

namespace {

using helix::ui::FirefliesMode;

std::vector<size_t> swarm_sizes(const FirefliesSim& sim) {
    std::vector<size_t> sizes(sim.baits().size(), 0);
    for (const FirefliesSim::Fly& f : sim.flies()) {
        sizes[f.bait]++;
    }
    return sizes;
}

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

TEST_CASE("ten minutes of fireflies runs every mode and never orphans a fly",
          "[screensaver][fireflies_sim]") {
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

TEST_CASE("a split hands every other fly to a new bait", "[screensaver][fireflies_sim]") {
    Swarm s(33);
    s.run_for(1000);
    if (s.sim.baits_alive() == kFirefliesMaxBaits) {
        REQUIRE(s.sim.begin_mode(FirefliesMode::MERGE, 0, s.rng));
    }
    REQUIRE(s.sim.baits_alive() < kFirefliesMaxBaits);
    const std::vector<size_t> before = swarm_sizes(s.sim);
    size_t parent = 0;
    for (size_t i = 0; i < before.size(); i++) {
        if (s.sim.baits()[i].alive && before[i] > before[parent]) {
            parent = i;
        }
    }
    const FirefliesSim::Bait parent_bait = s.sim.baits()[parent];
    std::vector<bool> was_alive;
    for (const FirefliesSim::Bait& b : s.sim.baits()) {
        was_alive.push_back(b.alive);
    }

    REQUIRE(s.sim.begin_mode(FirefliesMode::SPLIT, 0, s.rng));
    CHECK(s.sim.mode() == FirefliesMode::NORMAL);
    size_t born = kFirefliesMaxBaits;
    for (size_t i = 0; i < was_alive.size(); i++) {
        if (!was_alive[i] && s.sim.baits()[i].alive) {
            born = i;
        }
    }
    REQUIRE(born < kFirefliesMaxBaits);
    const std::vector<size_t> after = swarm_sizes(s.sim);
    const size_t c = before[parent];
    CHECK(after[parent] == (c + 1) / 2);
    CHECK(after[born] == c / 2);
    const FirefliesSim::Bait& child = s.sim.baits()[born];
    CHECK(std::fabs(wrap180(child.hue_deg - parent_bait.hue_deg - 120.0f)) < 0.01f);
    CHECK(same_vec(child.pos, parent_bait.pos));
    CHECK(child.vel.x == -parent_bait.vel.x);
    CHECK(every_fly_chases_a_live_bait(s.sim));

    // The split swarms go on drawing their hues apart by the same 120 degrees.
    s.run_for(1000, 10);
    CHECK(std::fabs(wrap180(s.sim.baits()[born].hue_deg - s.sim.baits()[parent].hue_deg - 120.0f)) <
          0.01f);
}

TEST_CASE("a merge moves the smallest swarm to the nearest other bait",
          "[screensaver][fireflies_sim]") {
    Swarm s(34);
    s.run_for(1000);
    for (int k = 0; k < 5 && s.sim.baits_alive() < 4; k++) {
        REQUIRE(s.sim.begin_mode(FirefliesMode::SPLIT, 0, s.rng));
    }
    REQUIRE(s.sim.baits_alive() >= 4);
    s.run_for(1000);
    const std::vector<size_t> before = swarm_sizes(s.sim);
    size_t smallest = kFirefliesMaxBaits;
    for (size_t i = 0; i < before.size(); i++) {
        if (s.sim.baits()[i].alive &&
            (smallest == kFirefliesMaxBaits || before[i] < before[smallest])) {
            smallest = i;
        }
    }
    size_t nearest = kFirefliesMaxBaits;
    for (size_t i = 0; i < before.size(); i++) {
        if (i == smallest || !s.sim.baits()[i].alive) {
            continue;
        }
        if (nearest == kFirefliesMaxBaits ||
            length(s.sim.baits()[i].pos - s.sim.baits()[smallest].pos) <
                length(s.sim.baits()[nearest].pos - s.sim.baits()[smallest].pos)) {
            nearest = i;
        }
    }
    REQUIRE(nearest < kFirefliesMaxBaits);
    const size_t alive = s.sim.baits_alive();

    REQUIRE(s.sim.begin_mode(FirefliesMode::MERGE, 0, s.rng));
    const std::vector<size_t> after = swarm_sizes(s.sim);
    CHECK(s.sim.baits_alive() == alive - 1);
    CHECK_FALSE(s.sim.baits()[smallest].alive);
    CHECK(after[smallest] == 0);
    CHECK(after[nearest] == before[nearest] + before[smallest]);
    CHECK(every_fly_chases_a_live_bait(s.sim));
}

TEST_CASE("stop halts the baits, loop circles them, hyperspeed triples them, a gust quadruples "
          "the wind",
          "[screensaver][fireflies_sim]") {
    using helix::ui::kFirefliesFlySpeed;
    const auto alive_baits = [](const FirefliesSim& sim) {
        std::vector<size_t> out;
        for (size_t i = 0; i < sim.baits().size(); i++) {
            if (sim.baits()[i].alive) {
                out.push_back(i);
            }
        }
        return out;
    };

    SECTION("stop") {
        Swarm s(35);
        s.run_for(1000);
        REQUIRE(s.sim.begin_mode(FirefliesMode::STOP, 5000, s.rng));
        s.run_for(1000);
        REQUIRE(s.sim.mode() == FirefliesMode::STOP);
        for (const size_t i : alive_baits(s.sim)) {
            CHECK(length(s.sim.baits()[i].vel) < 0.5f);
        }
    }

    SECTION("loop") {
        Swarm s(36);
        s.run_for(1000);
        REQUIRE(s.sim.begin_mode(FirefliesMode::LOOP, 6000, s.rng));
        s.run_for(1000, 10);
        const std::vector<size_t> baits = alive_baits(s.sim);
        std::vector<float> travelled(kFirefliesMaxBaits, 0.0f);
        helix::test::SampleChecks samples;
        constexpr int kLoopFrames = 300;
        for (int i = 0; i < kLoopFrames; i++) {
            std::vector<SaverVec3> was;
            for (const FirefliesSim::Bait& b : s.sim.baits()) {
                was.push_back(b.pos);
            }
            s.step(10);
            SAMPLE_REQUIRE(samples, s.sim.mode() == FirefliesMode::LOOP, i);
            for (const size_t b : baits) {
                const FirefliesSim::Bait& bait = s.sim.baits()[b];
                SAMPLE_REQUIRE(samples, length(bait.pos - bait.loop_centre) <= 20.0f, i);
                travelled[b] += length(bait.pos - was[b]);
            }
        }
        samples.done(static_cast<size_t>(kLoopFrames) * (1 + baits.size()));
        for (const size_t b : baits) {
            CHECK(travelled[b] >= 60.0f);
        }
    }

    SECTION("hyperspeed") {
        Swarm s(37);
        s.run_for(1000);
        REQUIRE(s.sim.begin_mode(FirefliesMode::HYPERSPEED, 3000, s.rng));
        float fastest = 0.0f;
        for (int i = 0; i < 100; i++) {
            s.step(10);
            for (const FirefliesSim::Fly& f : s.sim.flies()) {
                fastest = std::max(fastest, length(f.vel));
            }
        }
        CHECK(fastest > 1.5f * kFirefliesFlySpeed);
        s.run_for(2000, 10);
        REQUIRE(s.sim.mode() == FirefliesMode::NORMAL);
        s.run_for(2000, 10);
        size_t too_fast = 0;
        for (const FirefliesSim::Fly& f : s.sim.flies()) {
            too_fast += length(f.vel) <= kFirefliesFlySpeed + 1e-3f ? 0 : 1;
        }
        CHECK(too_fast == 0);
    }

    SECTION("wind gust") {
        Swarm s(38);
        s.run_for(1000);
        const float calm = length(s.sim.wind());
        REQUIRE(calm > 0.0f);
        REQUIRE(s.sim.begin_mode(FirefliesMode::WIND_GUST, 4000, s.rng));
        s.run_for(1000, 10);
        CHECK(length(s.sim.wind()) >= 3.0f * calm);
        s.run_for(3500, 10);
        REQUIRE(s.sim.mode() == FirefliesMode::NORMAL);
        CHECK(length(s.sim.wind()) <= 6.0f + 1e-3f);
    }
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

TEST_CASE("every changed fireflies pixel lies in a dirty box", "[screensaver][fireflies_sim]") {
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

TEST_CASE("an RGB565 swarm shows at least 60% of the light an XRGB8888 one does",
          "[screensaver][fireflies_sim]") {
    Swarm wide(44, 0, PixelFormat::XRGB8888, W, H);
    Swarm narrow(44, 0, PixelFormat::RGB565, W, H);
    wide.run_for(3000);
    narrow.run_for(3000);
    const size_t wide_lit = lit_pixels(wide.frame.target);
    REQUIRE(wide_lit > 500);
    CHECK(static_cast<double>(lit_pixels(narrow.frame.target)) >=
          0.6 * static_cast<double>(wide_lit));
}

TEST_CASE("glow brightens the swarm", "[screensaver][fireflies_sim]") {
    Swarm plain(42, 0, PixelFormat::XRGB8888, W, H);
    Swarm glowing(42, 0, PixelFormat::XRGB8888, W, H);
    REQUIRE(glowing.sim.begin_mode(FirefliesMode::GLOW, 5000, glowing.rng));
    plain.run_for(3000);
    glowing.run_for(3000);
    REQUIRE(glowing.sim.mode() == FirefliesMode::GLOW);
    REQUIRE(same_positions(plain.sim, glowing.sim));
    plain.step(0);
    glowing.step(0);
    const uint64_t plain_sum = light_sum(plain.frame);
    REQUIRE(plain_sum > 0);
    CHECK(static_cast<double>(light_sum(glowing.frame)) >= 1.3 * static_cast<double>(plain_sum));
}

// 60% is the design limit, not a measurement with headroom: level 0 runs close to it, and a
// change that pushes past it should be a deliberate retuning of the tiles or the ladder.
TEST_CASE("a fireflies frame dirties a fraction of the canvas", "[screensaver][fireflies_sim]") {
    Swarm s(45, 0, PixelFormat::XRGB8888, 800, 480);
    double dirty_px = 0;
    int frames = 0;
    for (uint32_t t = 0; t < 10000; t += helix::ui::kSaverFastPeriod) {
        s.step(helix::ui::kSaverFastPeriod);
        for (const DirtyRect& r : s.dirty) {
            dirty_px += static_cast<double>(r.area());
        }
        frames++;
    }
    CHECK(dirty_px / frames < 0.6 * 800.0 * 480.0);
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

TEST_CASE("each fireflies rung lights less than the one above", "[screensaver][fireflies_sim]") {
    std::vector<size_t> lit;
    for (size_t level = 0; level < kFirefliesLevelCount; level++) {
        Swarm s(52, level, PixelFormat::XRGB8888, 800, 480);
        s.run_for(4000);
        lit.push_back(lit_pixels(s.frame.target));
    }
    for (size_t level = 2; level < kFirefliesLevelCount; level++) {
        CAPTURE(level, lit[level - 1], lit[level]);
        CHECK(lit[level] < lit[level - 1]);
    }
}

TEST_CASE("a fireflies level draws only its first flies", "[screensaver][fireflies_sim]") {
    // Straight after init every tail is collapsed on its fly, so a frame shows bodies alone.
    const auto bodies_lit = [](size_t level) {
        Swarm s(54, level, PixelFormat::XRGB8888, 800, 480);
        s.step(0);
        return lit_pixels(s.frame.target);
    };
    const size_t all = bodies_lit(2);
    const size_t few = bodies_lit(kFirefliesLevelCount - 1);
    REQUIRE(all > 0);
    CAPTURE(all, few);
    CHECK(few > 0);
    CHECK(static_cast<double>(few) < 0.5 * static_cast<double>(all));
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
TEST_CASE("the fireflies bottom rung's redraw fits a 1-core board's budget",
          "[screensaver][fireflies_sim]") {
    const double bottom = fireflies_cost(kFirefliesLevelCount - 1);
    const double top = fireflies_cost(0);
    CAPTURE(bottom, top);
    CHECK(bottom < helix::test::budget_pct(1));
    CHECK(top > bottom);
}

TEST_CASE("a new wind heading during a gust never compounds the gust",
          "[screensaver][fireflies_sim]") {
    constexpr float kWindMax = 6.0f;
    constexpr float kGustMax = 4.0f * kWindMax;
    for (uint32_t seed = 1; seed <= 8; seed++) {
        CAPTURE(seed);
        Swarm s(seed, kMotionLevel, PixelFormat::XRGB8888, 20, 12);
        // Gust back to back, so every heading change lands inside a gust.
        const uint32_t changes_before = s.sim.wind_changes();
        float strongest = 0.0f;
        for (uint32_t t = 0; t < 60000; t += 100) {
            if (s.sim.mode() == FirefliesMode::NORMAL) {
                REQUIRE(s.sim.begin_mode(FirefliesMode::WIND_GUST, 4000, s.rng));
            }
            s.step(100);
            strongest = std::max(strongest, length(s.sim.wind()));
        }
        REQUIRE(s.sim.wind_changes() >= changes_before + 3);
        CHECK(strongest <= kGustMax + 1e-3f);
        // The last gust ends; the calm wind is back within its bounds at once and stays there.
        s.run_for(4000, 100);
        for (uint32_t t = 0; t < 3000; t += 100) {
            s.step(100);
            REQUIRE(s.sim.mode() == FirefliesMode::NORMAL);
            CHECK(length(s.sim.wind()) <= kWindMax + 1e-3f);
        }
    }
}

// ============================================================================
// FirefliesSim: the print
// ============================================================================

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

TEST_CASE("the swarm gathers into the percent every minute of a print",
          "[screensaver][fireflies_sim]") {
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

TEST_CASE("a long frame ends a gather the moment its six seconds pass inside it",
          "[screensaver][fireflies_sim]") {
    Swarm s(63, kMotionLevel, PixelFormat::XRGB8888, kMotionW, kMotionH,
            print_reading_for(ClockMode::COUNTDOWN, 50));
    while (s.sim.elapsed_ms() + 200 < helix::ui::kFirefliesGatherMs) {
        s.step();
    }
    REQUIRE(s.sim.gathering());
    s.step(400);
    REQUIRE(s.sim.elapsed_ms() > helix::ui::kFirefliesGatherMs + 10);
    CHECK_FALSE(s.sim.gathering());
}

TEST_CASE("a finished print holds DONE", "[screensaver][fireflies_sim]") {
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

    // A saver started after the print ended opens on DONE, not on a swarm flying in.
    Swarm late = printing_swarm(63, print_reading_for(ClockMode::DONE, 100));
    CHECK(late.sim.gathering());
    CHECK(share_on_text(late.sim, "DONE", late.sim.flies().size()) >= 0.9);
}

TEST_CASE("a finished print outside English holds a check mark", "[screensaver][fireflies_sim]") {
    const std::string check(1, helix::ui::kGlyphCheck);
    ClockReading counting = print_reading_for(ClockMode::COUNTDOWN, 50);
    counting.spell_states = false;
    Swarm s = printing_swarm(64, counting);
    s.run_for(5000);
    // The percent reads the same in every language.
    CHECK(std::string(s.sim.gather_text()) == "50%");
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

TEST_CASE("no gather happens without a print", "[screensaver][fireflies_sim]") {
    Swarm clock = printing_swarm(66, reading_at(hms(10, 8, 30)));
    // A print draws the same random numbers as no print until it ends.
    Swarm print = printing_swarm(66, print_reading_for(ClockMode::COUNTDOWN, 63));
    for (uint32_t t = 0; t < 70000; t += 1000) {
        clock.run_for(1000);
        print.run_for(1000);
        REQUIRE_FALSE(clock.sim.gathering());
        if (t == 4000) {
            REQUIRE(print.sim.gathering());
            CHECK(share_on_text(clock.sim, "63%", clock.sim.flies().size()) < 0.4);
        }
    }
    CHECK(clock.rng() == print.rng());
    CHECK(clock.sim.modes_begun(FirefliesMode::SPLIT) ==
          print.sim.modes_begun(FirefliesMode::SPLIT));
    for (size_t i = 0; i < clock.sim.baits().size(); i++) {
        CHECK(same_vec(clock.sim.baits()[i].pos, print.sim.baits()[i].pos));
    }
}

// ============================================================================
// FirefliesScreensaver
// ============================================================================

TEST_CASE_METHOD(LVGLTestFixture,
                 "a fireflies level request applies at once, frame period included",
                 "[screensaver][screensaver_fireflies]") {
    FirefliesScreensaver ss;
    ScreensaverStopOnExit<FirefliesScreensaver> stop_on_exit{ss};
    SaverTestAccess::set_fixed_seed(ss, 4);
    ss.start();
    REQUIRE(ss.is_active());

    const size_t last = kFirefliesLevelCount - 1;
    ss.request_level(last);
    CHECK(ss.level() == last);
    CHECK(SaverTestAccess::timer(ss)->period == kFirefliesLevels[last].period_ms);
    advance_saver(ss, 100);
    CHECK(ss.is_active());
    CHECK(ss.sim().level() == last);
}

#endif // HELIX_ENABLE_SCREENSAVER
