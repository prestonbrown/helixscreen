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

// What is particular to the eyes: the style sequence, when a swap may happen, the blink rhythm,
// and that the eyes and pupils stay where they belong. The sim contract covers dirty boxes,
// replay by seed and the heap.

using helix::test::check_replays;
using helix::test::diff_against;
using helix::test::frame_fnv1a;
using helix::test::kUnevenFrameMs;
using helix::test::SimRun;
using helix::test::TestFrame;
using helix::ui::ClockMode;
using helix::ui::eye_shape_distance;
using helix::ui::eye_shape_is_glyph;
using helix::ui::eyes_mood_for;
using helix::ui::eyes_next_style;
using helix::ui::eyes_pupil_distance;
using helix::ui::eyes_pupil_offset;
using helix::ui::EyesMood;
using helix::ui::EyesPupil;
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

TEST_CASE("an eyes run replays its styles and pixels from its seed", "[screensaver][eyes_sim]") {
    size_t most_styles = 0;
    auto run = [&most_styles](uint32_t seed) {
        SimRun<EyesSim> r(seed, kW, kH);
        r.init(0);
        std::vector<size_t> styles{r.sim.style()};
        // 50 s at the lowest level's 100 ms frames: past the longest first hold (40 s plus a
        // blink group), so a swap is replayed too.
        for (int i = 0; i < 500; i++) {
            r.step(100);
            if (r.sim.style() != styles.back()) {
                styles.push_back(r.sim.style());
            }
        }
        most_styles = std::max(most_styles, styles.size());
        return std::make_pair(styles, frame_fnv1a(r.frame.target));
    };
    check_replays(run, 1, 2);
    CHECK(most_styles >= 2);
}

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

TEST_CASE("blink groups start 2 to 6 s apart, a double blink counting once",
          "[screensaver][eyes_sim]") {
    // The second blink of a double starts this soon after the first ends.
    constexpr uint64_t kSameGroupMs = 400;
    size_t groups = 0;
    size_t doubles = 0;
    size_t outside = 0;
    for (uint32_t seed = 1; seed <= 2; seed++) {
        Behavior b(seed, kW, kH);
        bool shut_before = false;
        uint64_t last_end = 0;
        uint64_t group_start = 0;
        bool have_group = false;
        for (int i = 0; i < 9000; i++) {
            b.advance(10);
            const bool shut = b.sim().blink_closure() > 0.0f;
            const uint64_t now = b.sim().elapsed_ms();
            if (shut && !shut_before) {
                if (have_group && now - last_end < kSameGroupMs) {
                    doubles++;
                } else {
                    if (have_group) {
                        const uint64_t gap = now - group_start;
                        outside += (gap < 2000 || gap > 6000) ? 1 : 0;
                    }
                    groups++;
                    group_start = now;
                    have_group = true;
                }
            }
            if (!shut && shut_before) {
                last_end = now;
            }
            shut_before = shut;
        }
    }
    CHECK(groups >= 20);
    CHECK(doubles >= 1);
    CHECK(outside == 0);
}

TEST_CASE("the pair of eyes stays wholly on screen at every frame size",
          "[screensaver][eyes_sim]") {
    const std::pair<uint32_t, uint32_t> sizes[] = {
        {800, 480}, {480, 272}, {1024, 600}, {480, 800}, {321, 203}};
    size_t off_screen = 0;
    size_t moves = 0;
    for (const auto& [w, h] : sizes) {
        Behavior b(4, w, h);
        helix::ui::DirtyRect last = b.sim().pair_box();
        for (int i = 0; i < 1000; i++) {
            b.advance(66);
            const helix::ui::DirtyRect box = b.sim().pair_box();
            moves += box == last ? 0 : 1;
            last = box;
            off_screen += (box.x1 < 0 || box.y1 < 0 || box.x2 >= static_cast<int32_t>(w) ||
                           box.y2 >= static_cast<int32_t>(h))
                              ? 1
                              : 0;
        }
    }
    // The pair drifted and jumped, so the check saw it near the edges, not parked mid-screen.
    CHECK(moves > 100);
    CHECK(off_screen == 0);
}

TEST_CASE("the eyes keep out of the clock's corner, which moves at each swap",
          "[screensaver][eyes_sim]") {
    const std::pair<uint32_t, uint32_t> sizes[] = {
        {800, 480}, {480, 272}, {1024, 600}, {480, 800}, {321, 203}};
    size_t overlaps = 0;
    size_t off_screen = 0;
    size_t swaps = 0;
    size_t stayed = 0;
    for (const auto& [w, h] : sizes) {
        for (uint32_t seed = 1; seed <= 3; seed++) {
            Behavior b(seed, w, h);
            auto corner = b.sim().clock_corner();
            uint32_t seen = b.sim().swaps();
            for (int i = 0; i < 2500; i++) {
                b.advance(66);
                const helix::ui::DirtyRect clock = b.sim().clock_box();
                off_screen +=
                    (clock.x1 < 0 || clock.y1 < 0 || clock.x2 >= static_cast<int32_t>(w) ||
                     clock.y2 >= static_cast<int32_t>(h))
                        ? 1
                        : 0;
                overlaps += b.sim().pair_box().intersects(clock) ? 1 : 0;
                if (b.sim().swaps() != seen) {
                    seen = b.sim().swaps();
                    swaps++;
                    stayed += b.sim().clock_corner() == corner ? 1 : 0;
                    corner = b.sim().clock_corner();
                }
            }
        }
    }
    // Enough swaps went by for both rules to have had their chances.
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

TEST_CASE("the drawn pupils stay inside their eyes through a run, cross-eyed beats included",
          "[screensaver][eyes_sim]") {
    size_t escapes = 0;
    size_t moved = 0;
    for (uint32_t seed = 1; seed <= 2; seed++) {
        Behavior b(seed, 800, 480);
        helix::ui::APt last = b.sim().pupil_center(0);
        for (int i = 0; i < 1800; i++) {
            b.advance(33);
            const EyesSim& sim = b.sim();
            const auto& style = kEyesStyles[sim.style()];
            const float carried = (style.glossy ? style.highlight_r : style.pupil_r) * sim.scale();
            for (size_t e = 0; e < 2 && !eye_shape_is_glyph(style.shape); e++) {
                const helix::ui::APt c = sim.eye_center(e);
                const helix::ui::APt p = sim.pupil_center(e);
                escapes +=
                    eye_shape_distance(style, sim.scale(), p.x - c.x, p.y - c.y) > -carried ? 1 : 0;
            }
            const helix::ui::APt now = sim.pupil_center(0);
            moved += (now.x != last.x || now.y != last.y) ? 1 : 0;
            last = now;
        }
    }
    CHECK(moved > 100);
    CHECK(escapes == 0);
}

TEST_CASE("spiral and heart pupils stay inside the eye at every gaze and phase",
          "[screensaver][eyes_sim]") {
    size_t escapes = 0;
    size_t inside = 0;
    size_t styles = 0;
    for (size_t i = 0; i < kEyesStyleCount; i++) {
        const auto& style = kEyesStyles[i];
        if (style.pupil_kind == EyesPupil::DISC) {
            continue;
        }
        styles++;
        for (const float r : {40.0f, 110.0f, 240.0f}) {
            const float rad = style.pupil_r * r;
            const float edge = 0.5f * helix::ui::eyes_outline_px(r);
            for (int a = 0; a < 16; a++) {
                const float t = static_cast<float>(a) * 6.2831853f / 16.0f;
                const auto off =
                    eyes_pupil_offset(style, r, 2.5f * std::cos(t), 2.5f * std::sin(t));
                for (uint64_t ms = 0; ms < 1400; ms += 175) {
                    // Every point the pupil covers, out to half again its radius, lies inside
                    // the outline.
                    for (int gy = 0; gy <= 24; gy++) {
                        for (int gx = 0; gx <= 24; gx++) {
                            const float x = rad * (static_cast<float>(gx) / 8.0f - 1.5f);
                            const float y = rad * (static_cast<float>(gy) / 8.0f - 1.5f);
                            if (eyes_pupil_distance(style, r, x, y, ms) >= 0.0f) {
                                continue;
                            }
                            inside++;
                            escapes +=
                                eye_shape_distance(style, r, off.x + x, off.y + y) > -edge ? 1 : 0;
                        }
                    }
                }
            }
        }
    }
    CHECK(styles == 2);
    CHECK(inside > 10000);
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

    // The sim's own swaps follow the mood it is given.
    size_t swaps = 0;
    size_t happy = 0;
    for (uint32_t seed = 1; seed <= 4; seed++) {
        Behavior b(seed, kW, kH);
        b.run.sim.set_mood(EyesMood::HAPPY);
        uint32_t seen = b.sim().swaps();
        for (int i = 0; i < 8000; i++) {
            b.advance(50);
            if (b.sim().swaps() != seen) {
                seen = b.sim().swaps();
                swaps++;
                happy += kEyesStyles[b.sim().style()].mood == EyesMood::HAPPY ? 1 : 0;
            }
        }
    }
    CHECK(swaps > 40);
    CHECK(static_cast<double>(happy) / static_cast<double>(swaps) > 0.45);
}

TEST_CASE("a swap seldom lands on a rare style", "[screensaver][eyes_sim]") {
    std::minstd_rand rng(5);
    size_t current = 0;
    int rare = 0;
    constexpr int kPicks = 6000;
    for (int i = 0; i < kPicks; i++) {
        current = eyes_next_style(rng, current, EyesMood::CALM);
        rare += kEyesStyles[current].rare ? 1 : 0;
    }
    // A uniform pick would land on the one rare style about 1 time in 24.
    CHECK(rare > 0);
    CHECK(rare < kPicks / 40);
}

TEST_CASE("a wink closes one eye while the other stays open", "[screensaver][eyes_sim]") {
    size_t winked = 0;
    size_t lopsided = 0;
    for (uint32_t seed = 1; seed <= 3; seed++) {
        Behavior b(seed, kW, kH);
        for (int i = 0; i < 4000; i++) {
            b.advance(30);
            const EyesSim& sim = b.sim();
            const float c0 = sim.blink_closure(0);
            const float c1 = sim.blink_closure(1);
            if (c0 == c1 || sim.blink_closure() > 0.0f) {
                continue; // both open, or a blink closing both
            }
            winked++;
            lopsided += std::min(c0, c1) > 0.0f ? 1 : 0;
        }
    }
    CHECK(winked > 20);
    CHECK(lopsided == 0);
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

TEST_CASE("while the pair holds still, lids and brows repaint the strip they sweep, not the eye",
          "[screensaver][eyes_sim]") {
    int64_t repainted = 0;
    int64_t both_eyes = 0;
    for (uint32_t seed = 1; seed <= 3; seed++) {
        SimRun<EyesSim> r(seed, 320, 192);
        r.init(helix::ui::kEyesLevelCount - 1);
        for (int i = 0; i < 600; i++) {
            const size_t style = r.sim.style();
            const helix::ui::DirtyRect pair = r.sim.pair_box();
            r.step(100);
            if (i == 0 || r.sim.style() != style || !(r.sim.pair_box() == pair) ||
                r.dirty.empty()) {
                continue;
            }
            for (const helix::ui::DirtyRect& box : r.dirty) {
                repainted += box.area();
            }
            both_eyes += r.sim.eye_box(0).area() + r.sim.eye_box(1).area();
        }
    }
    REQUIRE(both_eyes > 0);
    // Blinks and expressions move both eyes' lids, so repainting each eye that changed comes
    // close to both eyes every frame; a blink's frames still sweep most of them.
    CHECK(repainted * 5 < both_eyes * 3);
}

#endif // HELIX_ENABLE_SCREENSAVER
