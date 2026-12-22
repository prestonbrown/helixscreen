// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "display_settings_manager.h"
#include "screensaver_analog_clock.h"
#include "screensaver_analog_clock_sim.h"
#include "screensaver_clock_reading.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <set>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::diff_against;
using helix::test::FrameDiff;
using helix::test::hms;
using helix::test::print_reading_for;
using helix::test::TestFrame;
using helix::ui::analog_style_for_run;
using helix::ui::AnalogClockScreensaver;
using helix::ui::AnalogClockSim;
using helix::ui::AnalogFace;
using helix::ui::AnalogStyle;
using helix::ui::AnalogText;
using helix::ui::AnalogTextRole;
using helix::ui::ClockInput;
using helix::ui::ClockMode;
using helix::ui::ClockPrintPhase;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
using helix::ui::kAnalogFaceShuffle;
using helix::ui::kAnalogStyleCount;
using helix::ui::PixelFormat;

namespace {

constexpr AnalogStyle kStyles[] = {AnalogStyle::CHRONOGRAPH, AnalogStyle::STATION,
                                   AnalogStyle::NEON, AnalogStyle::BAUHAUS, AnalogStyle::ORRERY};

/// Level 2 ticks once a second with no trails.
constexpr size_t kTickLevel = 2;

/// A sim on a frame, stepped with a reading the test sets.
struct AnalogRun {
    AnalogRun(AnalogStyle style, uint32_t w, uint32_t h, ClockReading r,
              PixelFormat format = PixelFormat::XRGB8888)
        : frame(w, h, format), face{style, r} {
        helix::ui::PixelWriter(frame.target).fill({});
    }
    void init(size_t level) {
        sim.init(frame.target, level, face);
    }
    void step(uint32_t dt_ms) {
        sim.step(dt_ms, frame.target, face, dirty);
    }

    TestFrame frame;
    AnalogFace face;
    AnalogClockSim sim;
    std::vector<DirtyRect> dirty;
};

bool places_text(const std::vector<AnalogText>& texts, AnalogTextRole role) {
    return std::any_of(texts.begin(), texts.end(),
                       [role](const AnalogText& t) { return t.role == role; });
}

} // namespace

TEST_CASE(
    "the clock face setting picks a face, and Shuffle never shows the same face twice running",
    "[screensaver][screensaver_analog_clock]") {
    CHECK(analog_style_for_run(1, false, -1, 7) == AnalogStyle::STATION);
    CHECK(analog_style_for_run(1, false, 1, 7) == AnalogStyle::STATION);

    std::set<int> seen;
    for (uint32_t draw = 0; draw < 40; draw++) {
        const auto next =
            static_cast<int>(analog_style_for_run(kAnalogFaceShuffle, false, 3, draw));
        CHECK(next != 3);
        seen.insert(next);
    }
    CHECK(seen.size() == kAnalogStyleCount - 1);
    // The Random saver shuffles whatever face is set.
    CHECK(analog_style_for_run(0, true, 0, 0) != AnalogStyle::CHRONOGRAPH);
}

TEST_CASE("every analog face's dirty boxes cover what it changes, with and without a print, at "
          "every level and across a drift step",
          "[screensaver][screensaver_analog_clock]") {
    const AnalogStyle style = GENERATE(from_range(std::begin(kStyles), std::end(kStyles)));
    const ClockMode mode = GENERATE(ClockMode::CLOCK, ClockMode::COUNTDOWN, ClockMode::PAUSED);
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    const size_t level = GENERATE(size_t{0}, kTickLevel);
    CAPTURE(static_cast<int>(style), static_cast<int>(mode), static_cast<int>(format), level);
    AnalogRun r(style, 400, 240, print_reading_for(mode, 40, hms(9, 41, 58)), format);
    r.init(level);
    size_t changed = 0;
    size_t uncovered = 0;
    for (int i = 0; i < 90; i++) {
        const std::vector<uint8_t> before = r.frame.snapshot();
        r.face.reading = print_reading_for(mode, 40, hms(9, 41, 58) + i * 33 / 1000);
        r.step(33);
        const FrameDiff d = diff_against(before, r.frame, r.dirty);
        changed += d.changed;
        uncovered += d.uncovered;
    }
    // A drift step lands with the next minute's redraw.
    const std::vector<uint8_t> before = r.frame.snapshot();
    r.face.reading = print_reading_for(mode, 40, hms(9, 43, 1));
    r.step(helix::ui::kClockDriftStepMs);
    uncovered += diff_against(before, r.frame, r.dirty).uncovered;
    CHECK(changed > 0);
    CHECK(uncovered == 0);
}

TEST_CASE("between ticks an analog frame writes nothing, and the dial redraws only when what it "
          "shows changes",
          "[screensaver][screensaver_analog_clock]") {
    const AnalogStyle style = GENERATE(from_range(std::begin(kStyles), std::end(kStyles)));
    CAPTURE(static_cast<int>(style));
    AnalogRun r(style, 400, 240, print_reading_for(ClockMode::COUNTDOWN, 40, hms(9, 41, 10)));
    r.init(kTickLevel);

    // The same second: no hand moves, no pixel is written.
    REQUIRE_FALSE(r.sim.prepare(100, r.frame.target, r.face));
    r.sim.compose(r.frame.target, r.dirty);
    CHECK(r.dirty.empty());

    // The next second moves the seconds hand; the dial stays.
    r.face.reading = print_reading_for(ClockMode::COUNTDOWN, 40, hms(9, 41, 11));
    CHECK_FALSE(r.sim.prepare(900, r.frame.target, r.face));
    r.sim.compose(r.frame.target, r.dirty);
    CHECK_FALSE(r.dirty.empty());

    // New progress redraws the dial, and the whole frame with it.
    r.face.reading = print_reading_for(ClockMode::COUNTDOWN, 41, hms(9, 41, 11));
    CHECK(r.sim.prepare(10, r.frame.target, r.face));
    r.sim.compose(r.frame.target, r.dirty);
    REQUIRE(r.dirty.size() == 1);
    CHECK(r.dirty[0] == DirtyRect::whole(400, 240));
}

TEST_CASE("every face's text sits on a small and a portrait screen at every drift",
          "[screensaver][screensaver_analog_clock]") {
    const AnalogStyle style = GENERATE(from_range(std::begin(kStyles), std::end(kStyles)));
    const auto size =
        GENERATE(std::pair<uint32_t, uint32_t>{480, 272}, std::pair<uint32_t, uint32_t>{480, 800});
    CAPTURE(static_cast<int>(style), size.first, size.second);
    const ClockMode mode = ClockMode::COUNTDOWN;
    AnalogRun r(style, size.first, size.second, print_reading_for(mode, 62, hms(10, 9, 36)));
    r.init(0);
    const DirtyRect screen =
        DirtyRect::whole(static_cast<int32_t>(size.first), static_cast<int32_t>(size.second));
    // Ten drift steps, each landing with the next minute, visit the corners of the drift range.
    for (int step = 0; step < 10; step++) {
        for (const AnalogText& t : r.sim.texts()) {
            CHECK(helix::test::contains(screen, t.box));
        }
        r.face.reading = print_reading_for(mode, 62, hms(10, 10 + step, 36));
        r.step(helix::ui::kClockDriftStepMs);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "the analog clock saver shows the face the setting names",
                 "[screensaver][screensaver_analog_clock]") {
    helix::DisplaySettingsManager::instance().set_screensaver_clock_face(
        static_cast<int>(AnalogStyle::NEON));
    AnalogClockScreensaver ss;
    ScreensaverStopOnExit<AnalogClockScreensaver> stop_on_exit{ss};
    ClockInput reported;
    reported.seconds_of_day = hms(14, 0);
    reported.print.phase = ClockPrintPhase::PRINTING;
    reported.print.remaining_s = hms(1, 0, 0);
    reported.print.progress_pct = 50;
    ss.set_input_source([&reported] { return reported; });
    ss.start();
    REQUIRE(ss.is_active());
    CHECK(ss.style() == AnalogStyle::NEON);
    CHECK(ss.clock().mode() == ClockMode::COUNTDOWN);
    REQUIRE(places_text(ss.sim().texts(), AnalogTextRole::COUNTDOWN));
    helix::DisplaySettingsManager::instance().set_screensaver_clock_face(0);
}

#endif // HELIX_ENABLE_SCREENSAVER
