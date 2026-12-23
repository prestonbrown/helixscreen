// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/screensaver_sim_kit.h"
#include "screensaver_analog_clock_sim.h"
#include "screensaver_clock_reading.h"
#include "screensaver_pixel_writer.h"

#include <set>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::hms;
using helix::test::print_reading_for;
using helix::test::TestFrame;
using helix::ui::AnalogClockSim;
using helix::ui::AnalogFace;
using helix::ui::AnalogStyle;
using helix::ui::ClockMode;
using helix::ui::ClockReading;
using helix::ui::DirtyRect;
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

} // namespace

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

#endif // HELIX_ENABLE_SCREENSAVER
