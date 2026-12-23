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
using helix::kClockFaceCount;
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

constexpr ClockFace kPainted[] = {ClockFace::CHRONOGRAPH, ClockFace::STATION, ClockFace::NEON,
                                  ClockFace::BAUHAUS,     ClockFace::ORRERY,  ClockFace::FLIP,
                                  ClockFace::NIXIE};

SaverLevelEntry entry(size_t level, bool too_heavy) {
    return SaverLevelEntry{level, too_heavy, "v", "b"};
}

} // namespace

TEST_CASE("every clock face round-trips through its stored name, and an unknown name reads Text",
          "[clock_face]") {
    for (size_t i = 0; i < kClockFaceCount; ++i) {
        const auto face = static_cast<ClockFace>(i);
        CHECK(helix::parse_clock_face(helix::clock_face_id(face)) == face);
    }
    CHECK(helix::parse_clock_face("") == ClockFace::TEXT);
    CHECK(helix::parse_clock_face("sundial") == ClockFace::TEXT);
}

TEST_CASE("a face shows from its minimum size up and Text below it", "[clock_face]") {
    for (const ClockFace face : kPainted) {
        CAPTURE(helix::clock_face_id(face));
        // The smallest square the face fits, found by growing one pixel at a time.
        int32_t side = 8;
        while (helix::clock_face_shown(face, side, side) != face) {
            REQUIRE(side < 600);
            ++side;
        }
        CHECK(helix::clock_face_measure_px(face, side, side) >= helix::clock_face_min_px(face));
        CHECK(helix::clock_face_shown(face, side - 1, side - 1) == ClockFace::TEXT);
    }
    CHECK(helix::clock_face_shown(ClockFace::TEXT, 400, 400) == ClockFace::TEXT);
}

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

TEST_CASE("a low-RAM board caps a face's canvas, and a capped face too small shows Text",
          "[clock_face]") {
    using helix::PlatformTier;
    CHECK(helix::clock_face_area_budget_px(PlatformTier::STANDARD) == 0);
    const int64_t embedded = helix::clock_face_area_budget_px(PlatformTier::EMBEDDED);
    const int64_t basic = helix::clock_face_area_budget_px(PlatformTier::BASIC);
    REQUIRE(embedded > 0);
    REQUIRE(basic > embedded);

    // No limit: a dial is the box's square, cards take the whole box.
    const auto dial = helix::clock_face_canvas(ClockFace::NEON, 300, 200, 0);
    CHECK(dial.w == 200);
    CHECK(dial.h == 200);
    const auto cards = helix::clock_face_canvas(ClockFace::FLIP, 300, 200, 0);
    CHECK(cards.w == 300);
    CHECK(cards.h == 200);

    // Under a budget the canvas shrinks to fit it, keeping its shape.
    for (const ClockFace face : kPainted) {
        CAPTURE(helix::clock_face_id(face));
        const auto capped = helix::clock_face_canvas(face, 400, 300, embedded);
        CHECK(static_cast<int64_t>(capped.w) * capped.h <= embedded);
        const auto free = helix::clock_face_canvas(face, 400, 300, 0);
        CHECK(capped.w * free.h == Catch::Approx(capped.h * free.w).epsilon(0.05));
    }
    // A small box under the budget is left as it is.
    const auto small = helix::clock_face_canvas(ClockFace::STATION, 100, 98, embedded);
    CHECK(small.w == 98);
}

TEST_CASE("an analog face without seconds writes nothing until the minute turns", "[clock_face]") {
    for (const bool seconds : {false, true}) {
        CAPTURE(seconds);
        TestFrame frame(160, 160, PixelFormat::XRGB8888);
        AnalogClockSim sim;
        sim.set_options({false, seconds, false});
        AnalogFace face{AnalogStyle::STATION, reading_at(hms(10, 0, 5))};
        sim.init(frame.target, 2, face);
        std::vector<DirtyRect> dirty;
        size_t frames_written = 0;
        for (int32_t s = 6; s < 60; ++s) {
            face.reading = reading_at(hms(10, 0, s));
            sim.step(1000, frame.target, face, dirty);
            frames_written += dirty.empty() ? 0 : 1;
        }
        // With seconds the hand moves every second; without, nothing moves inside the minute.
        CHECK(frames_written == (seconds ? 54u : 0u));
        face.reading = reading_at(hms(10, 1, 0));
        sim.step(1000, frame.target, face, dirty);
        CHECK_FALSE(dirty.empty());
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
