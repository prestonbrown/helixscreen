// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../test_helpers/screensaver_sim_kit.h"
#include "screensaver_analog_clock_sim.h"
#include "screensaver_flip_clock_sim.h"
#include "screensaver_nixie_clock_sim.h"
#include "screensaver_pixel_writer.h"
#include "src/ui/panel_widgets/clock_face.h"

#include <algorithm>
#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ClockFace;
using helix::ClockFaceTempo;
using helix::test::hms;
using helix::test::reading_at;
using helix::test::TestFrame;
using helix::ui::AnalogClockSim;
using helix::ui::AnalogFace;
using helix::ui::AnalogStyle;
using helix::ui::DirtyRect;
using helix::ui::PixelFormat;
using helix::ui::SaverLevelEntry;

namespace {

SaverLevelEntry entry(size_t level, bool too_heavy) {
    return SaverLevelEntry{level, too_heavy, "v", "b"};
}

} // namespace

TEST_CASE("a face reuses its saver's measurement: seconds where the board affords them",
          "[clock_face]") {
    SECTION("too heavy: the bottom rung, a change a minute") {
        const ClockFaceTempo t = helix::clock_face_tempo(ClockFace::NEON, entry(2, true), 4);
        CHECK(t.level == 2);
        CHECK_FALSE(t.seconds);
    }
    SECTION("measured: the settled rung, never the saver's 16 ms top rung") {
        const ClockFaceTempo top = helix::clock_face_tempo(ClockFace::NEON, entry(0, false), 4);
        CHECK(top.level == helix::kClockTileFastestLevel);
        CHECK(top.seconds);
        CHECK(top.period_ms == helix::ui::kAnalogClockLevels[1].period_ms);
        const ClockFaceTempo low = helix::clock_face_tempo(ClockFace::NEON, entry(2, false), 4);
        CHECK(low.level == 2);
        CHECK(low.seconds);
    }
    SECTION("never measured: ticking seconds on two cores or more, none on one") {
        const ClockFaceTempo multi = helix::clock_face_tempo(ClockFace::STATION, std::nullopt, 2);
        CHECK(multi.level == 2);
        CHECK(multi.seconds);
        CHECK_FALSE(helix::clock_face_tempo(ClockFace::STATION, std::nullopt, 1).seconds);
    }
    SECTION("cards animate where their rung animates, and never show seconds") {
        const ClockFaceTempo flip = helix::clock_face_tempo(ClockFace::FLIP, entry(0, false), 4);
        CHECK(flip.level == 1);
        CHECK(helix::ui::kFlipClockLevels[flip.level].animate);
        CHECK_FALSE(flip.seconds);
        const size_t unmeasured = helix::clock_face_tempo(ClockFace::NIXIE, std::nullopt, 4).level;
        CHECK_FALSE(helix::ui::kNixieClockLevels[unmeasured].fade);
        const size_t heavy = helix::clock_face_tempo(ClockFace::NIXIE, entry(1, true), 4).level;
        CHECK_FALSE(helix::ui::kNixieClockLevels[heavy].fade);
    }
}

TEST_CASE("a face held still never drifts or relayouts, and a saver's face does", "[clock_face]") {
    for (const bool drift : {false, true}) {
        CAPTURE(drift);
        std::vector<DirtyRect> dirty;

        TestFrame dial(200, 200, PixelFormat::XRGB8888);
        AnalogClockSim sim;
        sim.set_options({drift, true, true});
        AnalogFace analog{AnalogStyle::NEON, reading_at(hms(10, 0, 0))};
        sim.init(dial.target, 2, analog);
        const float cx = sim.geom().cx;
        const float cy = sim.geom().cy;
        bool moved = false;
        for (int32_t m = 1; m <= 10; ++m) {
            analog.reading = reading_at(hms(10, m, 0));
            sim.step(helix::ui::kClockDriftStepMs, dial.target, analog, dirty);
            moved = moved || sim.geom().cx != cx || sim.geom().cy != cy;
        }
        CHECK(moved == drift);

        // Cards write between minutes only to drift.
        TestFrame frame(220, 100, PixelFormat::XRGB8888);
        const helix::ui::FlipFace face = helix::ui::clock_face(hms(10, 0, 0), true);
        helix::ui::FlipClockSim flip;
        helix::ui::NixieClockSim nixie;
        flip.set_drift(drift);
        nixie.set_drift(drift);
        flip.init(frame.target, 2, face);
        bool flip_wrote = false;
        for (int i = 0; i < 10; ++i) {
            flip.step(helix::ui::kClockDriftStepMs, frame.target, face, dirty);
            flip_wrote = flip_wrote || !dirty.empty();
        }
        CHECK(flip_wrote == drift);

        TestFrame tubes(220, 100, PixelFormat::XRGB8888);
        nixie.init(tubes.target, 2, face);
        bool nixie_wrote = false;
        for (int i = 0; i < 10; ++i) {
            nixie.step(helix::ui::kClockDriftStepMs, tubes.target, face, dirty);
            nixie_wrote = nixie_wrote || !dirty.empty();
        }
        CHECK(nixie_wrote == drift);
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
