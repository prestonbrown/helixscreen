// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/screensaver_sim_kit.h"
#include "screensaver_eyes_sim.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

// What is particular to the eyes: the style sequence, when a swap may happen, and that the eyes
// and pupils stay where they belong. The sim contract covers dirty boxes,
// replay by seed and the heap.

using helix::test::diff_against;
using helix::test::kUnevenFrameMs;
using helix::test::SimRun;
using helix::test::TestFrame;
using helix::ui::ClockMode;
using helix::ui::eye_shape_distance;
using helix::ui::eye_shape_is_glyph;
using helix::ui::eyes_mood_for;
using helix::ui::eyes_next_style;
using helix::ui::eyes_pupil_offset;
using helix::ui::EyesMood;
using helix::ui::EyesSim;
using helix::ui::kEyesStyleCount;
using helix::ui::kEyesStyles;

namespace {

/// A small frame keeps the drawn run cheap; nothing here depends on the size.
constexpr uint32_t kW = 160;
constexpr uint32_t kH = 96;

/// A sim set up on a `w` x `h` frame, for runs that read its behavior through advance() and
/// draw nothing.
struct Behavior {
    Behavior(uint32_t seed, uint32_t w, uint32_t h) : run(seed, w, h) {
        run.init(0);
    }
    void advance(uint32_t dt_ms) {
        run.sim.advance(dt_ms, run.rng);
    }
    const EyesSim& sim() const {
        return run.sim;
    }
    SimRun<EyesSim> run;
};

} // namespace

TEST_CASE("the eyes never show one style twice in a row, and swap only while the lids are shut",
          "[screensaver][eyes_sim]") {
    size_t swaps = 0;
    size_t repeats = 0;
    size_t open_swaps = 0;
    // A common style holds 20 to 40 s, then waits for the next blink group (at most 6 s).
    uint64_t shortest_hold_ms = UINT64_MAX;
    uint64_t longest_hold_ms = 0;
    for (uint32_t seed = 1; seed <= 8; seed++) {
        Behavior b(seed, kW, kH);
        size_t style = b.sim().style();
        uint32_t seen = 0;
        uint64_t now_ms = 0;
        uint64_t shown_at_ms = 0;
        // 50 ms frames: shorter than the shut left after the swap at its middle, so the frame
        // that shows a new style lands inside the shut.
        for (int i = 0; i < 5200; i++) {
            b.advance(50);
            now_ms += 50;
            if (b.sim().swaps() == seen) {
                continue;
            }
            // The first style's hold starts mid-rhythm, and a rare style leaves early by design.
            if (seen > 0 && !kEyesStyles[style].rare) {
                shortest_hold_ms = std::min(shortest_hold_ms, now_ms - shown_at_ms);
                longest_hold_ms = std::max(longest_hold_ms, now_ms - shown_at_ms);
            }
            shown_at_ms = now_ms;
            seen = b.sim().swaps();
            swaps++;
            repeats += b.sim().style() == style ? 1 : 0;
            open_swaps += b.sim().blink_closure() < 1.0f ? 1 : 0;
            style = b.sim().style();
        }
    }
    // Eight 260 s runs, each swapping every 20 to 46 s.
    CHECK(swaps >= 32);
    CHECK(shortest_hold_ms >= 20000);
    CHECK(longest_hold_ms <= 46500);
    CHECK(repeats == 0);
    CHECK(open_swaps == 0);
}

TEST_CASE("the eyes stay on screen and out of the clock's corner, which moves at each swap",
          "[screensaver][eyes_sim]") {
    const std::pair<uint32_t, uint32_t> sizes[] = {
        {800, 480}, {480, 272}, {1024, 600}, {480, 800}, {321, 203}};
    size_t overlaps = 0;
    size_t off_screen = 0;
    size_t moves = 0;
    size_t swaps = 0;
    size_t stayed = 0;
    for (const auto& [w, h] : sizes) {
        const auto outside = [w = w, h = h](const helix::ui::DirtyRect& box) {
            return box.x1 < 0 || box.y1 < 0 || box.x2 >= static_cast<int32_t>(w) ||
                   box.y2 >= static_cast<int32_t>(h);
        };
        for (uint32_t seed = 1; seed <= 3; seed++) {
            Behavior b(seed, w, h);
            auto corner = b.sim().clock_corner();
            uint32_t seen = b.sim().swaps();
            helix::ui::DirtyRect last = b.sim().pair_box();
            for (int i = 0; i < 2500; i++) {
                b.advance(66);
                const helix::ui::DirtyRect clock = b.sim().clock_box();
                const helix::ui::DirtyRect pair = b.sim().pair_box();
                moves += pair == last ? 0 : 1;
                last = pair;
                off_screen += outside(clock) || outside(pair) ? 1 : 0;
                overlaps += pair.intersects(clock) ? 1 : 0;
                if (b.sim().swaps() != seen) {
                    seen = b.sim().swaps();
                    swaps++;
                    stayed += b.sim().clock_corner() == corner ? 1 : 0;
                    corner = b.sim().clock_corner();
                }
            }
        }
    }
    // The pair drifted and jumped, and enough swaps went by for both rules to have had a chance.
    CHECK(moves > 100);
    CHECK(swaps > 40);
    CHECK(overlaps == 0);
    CHECK(off_screen == 0);
    CHECK(stayed == 0);
}

TEST_CASE("a pupil stays inside its eye's shape at every gaze", "[screensaver][eyes_sim]") {
    size_t escapes = 0;
    size_t checked = 0;
    for (size_t i = 0; i < kEyesStyleCount; i++) {
        const auto& style = kEyesStyles[i];
        if (eye_shape_is_glyph(style.shape)) {
            continue; // a glyph draws no pupil
        }
        // A glossy eye's gaze carries its highlight instead of a pupil.
        const float carried = style.glossy ? style.highlight_r : style.pupil_r;
        for (const float r : {40.0f, 110.0f, 240.0f}) {
            for (int a = 0; a < 72; a++) {
                const float t = static_cast<float>(a) * 6.2831853f / 72.0f;
                for (const float m : {0.4f, 1.0f, 2.5f}) {
                    const auto off = eyes_pupil_offset(style, r, m * std::cos(t), m * std::sin(t));
                    escapes += eye_shape_distance(style, r, off.x, off.y) > -carried * r ? 1 : 0;
                    checked++;
                }
            }
        }
    }
    CHECK(checked > (kEyesStyleCount - 3) * 3 * 72 * 3);
    CHECK(escapes == 0);
}

TEST_CASE("a done print biases the swaps toward happy styles, a paused or failed one toward "
          "worried, and neither locks",
          "[screensaver][eyes_sim]") {
    CHECK(eyes_mood_for(ClockMode::DONE) == EyesMood::HAPPY);
    CHECK(eyes_mood_for(ClockMode::PAUSED) == EyesMood::WORRIED);
    CHECK(eyes_mood_for(ClockMode::FAILED) == EyesMood::WORRIED);
    for (const ClockMode m :
         {ClockMode::CLOCK, ClockMode::PROGRESS, ClockMode::COUNTDOWN, ClockMode::CANCELLED}) {
        CHECK(eyes_mood_for(m) == EyesMood::CALM);
    }

    // Share of picks landing on `mood`'s styles, and how many other styles showed up.
    auto picks = [](EyesMood mood, EyesMood group) {
        std::minstd_rand rng(11);
        size_t current = 0;
        int in_group = 0;
        std::vector<bool> others(kEyesStyleCount, false);
        constexpr int kPicks = 3000;
        for (int i = 0; i < kPicks; i++) {
            current = eyes_next_style(rng, current, mood);
            if (kEyesStyles[current].mood == group) {
                in_group++;
            } else {
                others[current] = true;
            }
        }
        return std::make_pair(static_cast<double>(in_group) / kPicks,
                              std::count(others.begin(), others.end(), true));
    };
    for (const EyesMood group : {EyesMood::HAPPY, EyesMood::WORRIED}) {
        CAPTURE(static_cast<int>(group));
        const auto calm = picks(EyesMood::CALM, group);
        const auto biased = picks(group, group);
        CHECK(calm.first < 0.2);
        CHECK(biased.first > 0.55);
        CHECK(biased.first < 0.85);
        // Still varied: nearly every other style turns up under the bias.
        CHECK(biased.second >= static_cast<long>(kEyesStyleCount) - 4);
    }
}

// [slow]: 8,000 frames, each compared pixel by pixel with a fresh paint.
TEST_CASE("each frame's partial repaint matches the whole picture painted afresh, and its "
          "boxes cover every changed pixel",
          "[screensaver][eyes_sim][slow]") {
    using helix::ui::PixelFormat;
    // Blinks, winks, dozes, expressions, tears, drift and swaps all pass through 40 s of a run.
    for (const PixelFormat format : {PixelFormat::XRGB8888, PixelFormat::RGB565}) {
        CAPTURE(static_cast<int>(format));
        size_t frames = 0;
        size_t uncovered = 0;
        size_t off = 0;
        int worst = 0;
        for (const size_t level : {size_t{0}, helix::ui::kEyesLevelCount - 1}) {
            for (uint32_t seed = 1; seed <= 2; seed++) {
                SimRun<EyesSim> r(seed, kW, kH, format);
                r.init(level);
                TestFrame fresh(kW, kH, format);
                std::vector<helix::ui::DirtyRect> scratch;
                for (uint32_t t = 0, i = 0; t < 40000; i++) {
                    const uint32_t dt = kUnevenFrameMs[i % std::size(kUnevenFrameMs)];
                    t += dt;
                    const std::vector<uint8_t> before = r.frame.snapshot();
                    r.step(dt);
                    uncovered += diff_against(before, r.frame, r.dirty).uncovered;
                    r.sim.restore(fresh.target, helix::ui::DirtyRect::whole(kW, kH), scratch);
                    for (int32_t y = 0; y < static_cast<int32_t>(kH); y++) {
                        for (int32_t x = 0; x < static_cast<int32_t>(kW); x++) {
                            const helix::ui::Rgb a = r.frame.at(x, y);
                            const helix::ui::Rgb b = fresh.at(x, y);
                            const int d = std::max(
                                {std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b)});
                            worst = std::max(worst, d);
                            off += d > 0 ? 1 : 0;
                        }
                    }
                    frames++;
                }
            }
        }
        CHECK(frames > 2000);
        CHECK(uncovered == 0);
        if (format == PixelFormat::RGB565) {
            // The dither follows each pixel's place on screen, so a 16 bpp frame matches exactly:
            // moved pixels would carry their old place's pattern.
            CHECK(worst == 0);
        } else {
            // A pair that drifts moves its drawn pixels, which can round a hair differently
            // from painting them at the new place: never by more than a level.
            CHECK(worst <= 1);
            CHECK(off * 1000 < frames * kW * kH);
        }
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
