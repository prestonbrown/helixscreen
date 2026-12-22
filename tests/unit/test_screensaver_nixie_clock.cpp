// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_clock_reading.h"
#include "screensaver_flip_clock_sim.h"
#include "screensaver_nixie_clock.h"
#include "screensaver_nixie_clock_sim.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_print_colors.h"

#include <algorithm>
#include <array>
#include <set>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::bytes_differing;
using helix::test::hms;
using helix::test::TestFrame;
using helix::ui::clock_face;
using helix::ui::ClockMode;
using helix::ui::DirtyRect;
using helix::ui::FlipFace;
using helix::ui::FlipLayout;
using helix::ui::kNixieClockLevelCount;
using helix::ui::kNixieClockLevels;
using helix::ui::kNixieCycleEveryMs;
using helix::ui::kNixieCycleStepMs;
using helix::ui::kNixieFadeMs;
using helix::ui::kNixieTubeGeometry;
using helix::ui::NixieClockSim;
using helix::ui::PixelFormat;
using helix::ui::PixelWriter;

namespace {

/// Sum of the red channel over `box`: how brightly it glows.
uint64_t red_in(const TestFrame& frame, const DirtyRect& box) {
    const PixelWriter writer(frame.target);
    uint64_t sum = 0;
    for (int32_t y = box.y1; y <= box.y2; y++) {
        for (int32_t x = box.x1; x <= box.x2; x++) {
            sum += writer.get(x, y).r;
        }
    }
    return sum;
}

std::vector<uint8_t> box_bytes(const TestFrame& frame, const DirtyRect& box) {
    std::vector<uint8_t> out;
    const uint32_t bpp = helix::ui::pixel_bytes(frame.target.format);
    for (int32_t y = box.y1; y <= box.y2; y++) {
        const size_t row = static_cast<size_t>(y) * frame.target.stride;
        out.insert(out.end(), frame.bytes.begin() + static_cast<ptrdiff_t>(row + box.x1 * bpp),
                   frame.bytes.begin() + static_cast<ptrdiff_t>(row + (box.x2 + 1) * bpp));
    }
    return out;
}

bool inside(const DirtyRect& inner, const DirtyRect& outer) {
    return inner.x1 >= outer.x1 && inner.y1 >= outer.y1 && inner.x2 <= outer.x2 &&
           inner.y2 <= outer.y2;
}

/// Steps `sim` by `total_ms` in frames of `frame_ms` showing `face`.
void run_for(NixieClockSim& sim, TestFrame& frame, const FlipFace& face, uint32_t total_ms,
             uint32_t frame_ms = 33) {
    std::vector<DirtyRect> dirty;
    for (uint32_t t = 0; t < total_ms; t += frame_ms) {
        sim.step(frame_ms, frame.target, face, dirty);
    }
}

} // namespace

// The tubes

TEST_CASE("a numeral change redraws only its tube, fading or at once, and nothing in between",
          "[screensaver][screensaver_nixie_clock]") {
    TestFrame frame(480, 272, PixelFormat::XRGB8888);
    NixieClockSim sim;
    const FlipFace first = clock_face(hms(10, 8), true);
    sim.init(frame.target, 0, first);
    const DirtyRect glow = sim.glow_box(3);
    const std::vector<uint8_t> start = box_bytes(frame, glow);
    const uint64_t red_start = red_in(frame, glow);

    std::vector<DirtyRect> dirty;
    const std::vector<uint8_t> untouched = frame.bytes;
    for (int i = 0; i < 100; i++) {
        sim.step(16, frame.target, first, dirty);
        CHECK(dirty.empty());
    }
    CHECK(bytes_differing(frame.bytes, untouched) == 0);

    const FlipFace next = clock_face(hms(10, 9), true);
    sim.step(0, frame.target, next, dirty);
    CHECK(sim.fading());
    CHECK(sim.fade_progress(0) == 1.0f);
    CHECK(sim.fade_progress(3) == 0.0f);
    CHECK(sim.lit(3) == '9');
    // Nothing has warmed yet: the tube still shows the old numeral alone.
    CHECK(bytes_differing(box_bytes(frame, glow), start) == 0);

    sim.step(kNixieFadeMs / 2, frame.target, next, dirty);
    CHECK(sim.fade_progress(3) == Catch::Approx(0.5f));
    REQUIRE(dirty.size() == 1);
    CHECK(dirty[0] == glow);
    const std::vector<uint8_t> half = box_bytes(frame, glow);
    const uint64_t red_half = red_in(frame, glow);
    CHECK(bytes_differing(half, start) > 0);

    sim.step(kNixieFadeMs / 2, frame.target, next, dirty);
    CHECK_FALSE(sim.fading());
    const std::vector<uint8_t> end = box_bytes(frame, glow);
    CHECK(bytes_differing(end, half) > 0);

    // Halfway both numerals glow at half strength: less than both at full, more than none.
    const uint64_t red_end = red_in(frame, glow);
    CHECK(red_half < red_start + red_end);
    CHECK(red_half > std::min(red_start, red_end) / 2);
    // The finished fade draws exactly what a still tube of the new numeral draws.
    TestFrame still(480, 272, PixelFormat::XRGB8888);
    NixieClockSim fresh;
    fresh.init(still.target, 0, next);
    CHECK(bytes_differing(end, box_bytes(still, glow)) == 0);

    // A level that does not fade swaps at once, and finishes a fade it is asked to replace.
    REQUIRE_FALSE(kNixieClockLevels[kNixieClockLevelCount - 1].fade);
    NixieClockSim swapping;
    swapping.init(still.target, kNixieClockLevelCount - 1, first);
    swapping.step(0, still.target, next, dirty);
    CHECK_FALSE(swapping.fading());
    CHECK(dirty.size() == 1);
    const FlipFace later = clock_face(hms(10, 10), true);
    sim.step(0, frame.target, later, dirty);
    REQUIRE(sim.fading());
    sim.request_level(kNixieClockLevelCount - 1);
    sim.step(0, frame.target, later, dirty);
    CHECK_FALSE(sim.fading());
    CHECK(sim.level() == kNixieClockLevelCount - 1);
}

// Cathode cycling

TEST_CASE("every ten minutes of idle time the tubes run through all ten numerals and fade back",
          "[screensaver][screensaver_nixie_clock]") {
    TestFrame frame(480, 272, PixelFormat::XRGB8888);
    NixieClockSim sim;
    const FlipFace face = clock_face(hms(10, 8), true);
    sim.init(frame.target, 0, face);

    // The cycle starts once the period has passed; frames the drift relayouts do not count, so
    // it may start a few frames late.
    std::vector<DirtyRect> dirty;
    uint32_t elapsed = 0;
    while (!sim.cycling() && elapsed < kNixieCycleEveryMs + 5000) {
        sim.step(100, frame.target, face, dirty);
        elapsed += 100;
    }
    REQUIRE(sim.cycling());
    CHECK(elapsed >= kNixieCycleEveryMs);
    CHECK(elapsed < kNixieCycleEveryMs + 2000);

    std::set<char> shown;
    while (sim.cycling()) {
        shown.insert(sim.lit(3));
        // A drift step during the cycle would end it; none falls this close.
        sim.step(kNixieCycleStepMs / 2, frame.target, face, dirty);
    }
    CHECK(shown.size() == 10);
    // Back on the face's numerals, fading in.
    CHECK(sim.lit(0) == '1');
    CHECK(sim.lit(3) == '8');
    run_for(sim, frame, face, kNixieFadeMs, 16);
    CHECK_FALSE(sim.fading());

    // Neither the level that does not fade nor a print counting down cycles.
    sim.init(frame.target, kNixieClockLevelCount - 1, face);
    run_for(sim, frame, face, kNixieCycleEveryMs + 5000, 250);
    CHECK_FALSE(sim.cycling());
    const FlipFace counting =
        helix::ui::flip_face(helix::test::print_reading_for(ClockMode::COUNTDOWN, 40));
    sim.init(frame.target, 0, counting);
    run_for(sim, frame, counting, kNixieCycleEveryMs + 5000, 100);
    CHECK_FALSE(sim.cycling());
}

// Layout, print and memory

TEST_CASE("the tubes, colon tubes and their sealed tips fit every screen at the widest drift",
          "[screensaver][screensaver_nixie_clock]") {
    struct Screen {
        int32_t w;
        int32_t h;
    };
    const Screen screen = GENERATE(Screen{800, 480}, Screen{480, 272}, Screen{480, 320},
                                   Screen{1024, 600}, Screen{480, 800});
    CAPTURE(screen.w, screen.h);
    const ClockMode mode =
        GENERATE(ClockMode::CLOCK, ClockMode::COUNTDOWN, ClockMode::PAUSED, ClockMode::DONE);
    CAPTURE(static_cast<int>(mode));
    const FlipFace face = mode == ClockMode::CLOCK
                              ? clock_face(hms(22, 48), false)
                              : helix::ui::flip_face(helix::test::print_reading_for(mode, 40));
    TestFrame frame(static_cast<uint32_t>(screen.w), static_cast<uint32_t>(screen.h),
                    PixelFormat::XRGB8888);
    NixieClockSim sim;
    sim.init(frame.target, 0, face);
    const DirtyRect whole{0, 0, screen.w - 1, screen.h - 1};
    helix::ui::ClockDrift drift;
    drift.set_range(helix::ui::flip_centred_bounds(screen.w, screen.h, face.shape, face.sub_shape,
                                                   face.sub_colons, face.sub_meridiem,
                                                   kNixieTubeGeometry),
                    screen.w, screen.h);
    helix::test::SampleChecks corners;
    size_t corner_checks = 0;
    for (const int32_t sx : {-1, 1}) {
        for (const int32_t sy : {-1, 1}) {
            CAPTURE(sx, sy);
            const FlipLayout layout = helix::ui::layout_flip_cards(
                screen.w, screen.h, face.shape, face.sub_shape, sx * drift.max_dx,
                sy * drift.max_dy, face.sub_colons, face.sub_meridiem, kNixieTubeGeometry);
            SAMPLE_CHECK(corners, inside(layout.bounds(), whole), 0);
            corner_checks++;
            // Each tube's and colon tube's tip moves with its box.
            const FlipLayout& still = sim.layout();
            for (size_t i = 0; i < layout.card_count + size_t{layout.sub_count}; i++) {
                const DirtyRect tip = sim.tip_box(i);
                const int32_t dx = layout.cards[i].x1 - still.cards[i].x1;
                const int32_t dy = layout.cards[i].y1 - still.cards[i].y1;
                const DirtyRect moved{tip.x1 + dx, tip.y1 + dy, tip.x2 + dx, tip.y2 + dy};
                SAMPLE_CHECK(corners, inside(moved, whole), i);
                corner_checks++;
            }
            for (size_t c = 0; c < layout.colon_count; c++) {
                SAMPLE_CHECK(corners, inside(layout.colons[c], whole), c);
                const DirtyRect tip = sim.colon_tip_box(c);
                const int32_t dx = layout.colons[c].x1 - still.colons[c].x1;
                const int32_t dy = layout.colons[c].y1 - still.colons[c].y1;
                const DirtyRect moved{tip.x1 + dx, tip.y1 + dy, tip.x2 + dx, tip.y2 + dy};
                SAMPLE_CHECK(corners, inside(moved, whole), c);
                corner_checks += 2;
            }
        }
    }
    corners.done(corner_checks);
}

TEST_CASE("the cached tube art is sized for the screen and freed by clear",
          "[screensaver][screensaver_nixie_clock]") {
    struct Screen {
        uint32_t w;
        uint32_t h;
        size_t clock_cap;
    };
    // Four tubes for the time at 800x480 (the K-Touch's panel too) and at the smallest
    // breakpoint: the tube bases plus ten digits' glow.
    const Screen screen = GENERATE(Screen{800, 480, 500 * 1024}, Screen{480, 272, 200 * 1024});
    CAPTURE(screen.w, screen.h);
    TestFrame frame(screen.w, screen.h, PixelFormat::RGB565);
    NixieClockSim sim;
    sim.init(frame.target, 0, clock_face(hms(10, 8), true));
    const size_t clock_bytes = sim.heap_bytes();
    CAPTURE(clock_bytes);
    CHECK(clock_bytes > 0);
    CHECK(clock_bytes < screen.clock_cap);

    // A countdown adds the small tubes' art and the large tubes shrink.
    sim.init(frame.target, 0,
             helix::ui::flip_face(helix::test::print_reading_for(ClockMode::COUNTDOWN, 40)));
    CAPTURE(sim.heap_bytes());
    CHECK(sim.heap_bytes() < clock_bytes);
    sim.clear();
    CHECK(sim.heap_bytes() == 0);
}

#endif // HELIX_ENABLE_SCREENSAVER
