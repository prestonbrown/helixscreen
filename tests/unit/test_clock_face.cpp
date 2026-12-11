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
using helix::ui::AnalogClockOptions;
using helix::ui::AnalogClockSim;
using helix::ui::AnalogFace;
using helix::ui::AnalogStyle;
using helix::ui::AnalogText;
using helix::ui::AnalogTextRole;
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

TEST_CASE("a 1x1 clock shows a dial at 800x480 and Text at 480x320", "[clock_face]") {
    // A one-cell tile's content box: about 100x98 at 800x480 and 70x64 at 480x320.
    CHECK(helix::clock_face_shown(ClockFace::STATION, 100, 98) == ClockFace::STATION);
    CHECK(helix::clock_face_shown(ClockFace::FLIP, 100, 98) == ClockFace::FLIP);
    for (const ClockFace face : kPainted) {
        CAPTURE(helix::clock_face_id(face));
        CHECK(helix::clock_face_shown(face, 70, 64) == ClockFace::TEXT);
    }
    // The chronograph fits wherever a plain dial does, without its subdials.
    CHECK(helix::clock_face_shown(ClockFace::CHRONOGRAPH, 100, 98) == ClockFace::CHRONOGRAPH);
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

TEST_CASE("the wait to the next whole minute", "[clock_face]") {
    CHECK(helix::clock_ms_to_next_minute(hms(10, 0, 0), 0) == 60000);
    CHECK(helix::clock_ms_to_next_minute(hms(10, 0, 59), 999) == 1);
    CHECK(helix::clock_ms_to_next_minute(hms(10, 0, 30), 250) == 29750);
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

TEST_CASE("a face held still never drifts, and a saver's face does", "[clock_face]") {
    for (const bool drift : {false, true}) {
        CAPTURE(drift);
        TestFrame frame(200, 200, PixelFormat::XRGB8888);
        AnalogClockSim sim;
        sim.set_options({drift, true, true});
        AnalogFace face{AnalogStyle::NEON, reading_at(hms(10, 0, 0))};
        sim.init(frame.target, 2, face);
        const float cx = sim.geom().cx;
        const float cy = sim.geom().cy;
        std::vector<DirtyRect> dirty;
        bool moved = false;
        for (int32_t m = 1; m <= 10; ++m) {
            face.reading = reading_at(hms(10, m, 0));
            sim.step(helix::ui::kClockDriftStepMs, frame.target, face, dirty);
            moved = moved || sim.geom().cx != cx || sim.geom().cy != cy;
        }
        CHECK(moved == drift);
    }
}

TEST_CASE("held-still cards never relayout between minutes", "[clock_face]") {
    for (const bool drift : {false, true}) {
        CAPTURE(drift);
        TestFrame frame(220, 100, PixelFormat::XRGB8888);
        const helix::ui::FlipFace face = helix::ui::clock_face(hms(10, 0, 0), true);
        helix::ui::FlipClockSim flip;
        helix::ui::NixieClockSim nixie;
        flip.set_drift(drift);
        nixie.set_drift(drift);
        flip.init(frame.target, 2, face);
        std::vector<DirtyRect> dirty;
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

TEST_CASE("flip cards take their gray from the card they are seen on, never from a key",
          "[clock_face]") {
    using helix::ui::FlipClockSim;
    const helix::ui::FlipFace face = helix::ui::clock_face(hms(10, 0, 0), true);
    struct Case {
        helix::ui::Rgb backdrop;
        std::optional<helix::ui::Rgb> seen_on;
        helix::ui::Rgb card_top;
    };
    const Case cases[] = {
        // A black card keyed one blue step off black: still black's cards.
        {{0, 0, 1}, helix::ui::Rgb{0, 0, 0}, FlipClockSim::kCardTop},
        // A dark gray card, keyed: the lighter cards.
        {{40, 40, 43}, helix::ui::Rgb{40, 40, 42}, FlipClockSim::kCardTopOnDark},
        // The saver's black backdrop: the original cards.
        {FlipClockSim::kBackground, std::nullopt, FlipClockSim::kCardTop},
    };
    for (const Case& c : cases) {
        TestFrame frame(220, 100, PixelFormat::XRGB8888);
        FlipClockSim sim;
        sim.set_drift(false);
        sim.set_backdrop(c.backdrop, c.seen_on);
        sim.init(frame.target, 2, face);
        const DirtyRect card = sim.layout().cards[0];
        // Inside the card's top half, clear of its corner and above the glyph.
        const helix::ui::Rgb px = frame.at(card.x1 + sim.layout().corner + 1, card.y1 + 1);
        CHECK(px == c.card_top);
    }
}

TEST_CASE("Bauhaus without its column centers the dial and places no column text", "[clock_face]") {
    const helix::ui::AnalogGeom g = helix::ui::analog_layout(AnalogStyle::BAUHAUS, 300, 200, false);
    CHECK(g.cx == Catch::Approx(150.0f));
    CHECK(g.col_w == 0.0f);

    TestFrame frame(300, 200, PixelFormat::XRGB8888);
    AnalogClockSim sim;
    sim.set_options({false, true, false});
    sim.init(frame.target, 2, AnalogFace{AnalogStyle::BAUHAUS, reading_at(hms(10, 8, 30))});
    for (const AnalogText& t : sim.texts()) {
        CHECK(t.role != AnalogTextRole::COLUMN_WEEKDAY);
        CHECK(t.role != AnalogTextRole::COLUMN_DATE);
    }
    // The saver keeps its column.
    const helix::ui::AnalogGeom saver = helix::ui::analog_layout(AnalogStyle::BAUHAUS, 300, 200);
    CHECK(saver.col_w > 0.0f);
}

namespace {

/// A still tile chronograph on a `side` square reading `reading`, leaving out text boxes under
/// `min_text_px`.
struct ChronoRun {
    ChronoRun(int32_t side, int32_t min_text_px,
              helix::ui::ClockReading reading = reading_at(hms(15, 0, 0)))
        : frame(side, side, PixelFormat::XRGB8888) {
        AnalogClockOptions options;
        options.drift = false;
        options.side_column = false;
        options.min_text_px = min_text_px;
        options.min_subdial_dial_px = helix::kClockMinChronoSubdialPx;
        sim.set_options(options);
        // Three o'clock by default: the hands stand clear of the weekday subdial's left half.
        sim.init(frame.target, 2, AnalogFace{AnalogStyle::CHRONOGRAPH, reading});
    }
    size_t count(AnalogTextRole role) const {
        return static_cast<size_t>(
            std::count_if(sim.texts().begin(), sim.texts().end(),
                          [role](const AnalogText& t) { return t.role == role; }));
    }
    /// The box round every text of `role`.
    DirtyRect box_of(AnalogTextRole role) const {
        DirtyRect box{static_cast<int32_t>(frame.target.w), static_cast<int32_t>(frame.target.h),
                      -1, -1};
        for (const AnalogText& t : sim.texts()) {
            if (t.role == role) {
                box.x1 = std::min(box.x1, t.box.x1);
                box.y1 = std::min(box.y1, t.box.y1);
                box.x2 = std::max(box.x2, t.box.x2);
                box.y2 = std::max(box.y2, t.box.y2);
            }
        }
        return box;
    }
    TestFrame frame;
    AnalogClockSim sim;
};

/// The smallest clock text's line height on an 800x480 screen.
constexpr int32_t kMinText = 16;
/// A 2x1 tile's dial at 800x480, under the subdials' size; an EMBEDDED board's capped canvas,
/// over it.
constexpr int32_t kTileDial = 98;
constexpr int32_t kCappedDial = 128;

} // namespace

TEST_CASE("a tile chronograph under its subdial size is a plain dial, and over it keeps its "
          "subdials whose texts are too small to read",
          "[clock_face]") {
    // Under the size, no subdial, even where its weekday letters would be legible.
    CHECK(ChronoRun(kTileDial, 0).count(AnalogTextRole::WEEKDAY_LETTER) == 0);

    // Over it, the subdials are drawn; their letters only where legible.
    const ChronoRun every(kCappedDial, 0);
    REQUIRE(every.count(AnalogTextRole::WEEKDAY_LETTER) == 7);
    const ChronoRun capped(kCappedDial, kMinText);
    CHECK(capped.count(AnalogTextRole::WEEKDAY_LETTER) == 0);
    // The weekday subdial is painted the same with its letters left out.
    const DirtyRect sub = every.box_of(AnalogTextRole::WEEKDAY_LETTER);
    size_t differ = 0;
    for (int32_t y = sub.y1; y <= sub.y2; ++y) {
        for (int32_t x = sub.x1; x <= sub.x2; ++x) {
            differ += every.frame.at(x, y) == capped.frame.at(x, y) ? 0 : 1;
        }
    }
    CHECK(differ == 0);

    // A dial large enough for the letters at that height.
    const ChronoRun large(800, kMinText);
    CHECK(large.count(AnalogTextRole::WEEKDAY_LETTER) == 7);
    CHECK(large.count(AnalogTextRole::DATE_WINDOW) == 1);
}

TEST_CASE("a tile chronograph under its subdial size shows no print reading", "[clock_face]") {
    using helix::test::print_reading_for;
    using helix::ui::ClockMode;
    const auto counting = print_reading_for(ClockMode::COUNTDOWN, 62, hms(15, 0, 0));
    const auto done = print_reading_for(ClockMode::DONE, 100, hms(15, 0, 0));

    const ChronoRun plain(kTileDial, 0, counting);
    CHECK(plain.count(AnalogTextRole::VALUE_PRINT) == 0);
    CHECK(plain.count(AnalogTextRole::VALUE_ENDS) == 0);
    CHECK(ChronoRun(kTileDial, 0, done).count(AnalogTextRole::STATE_WORD) == 0);

    const ChronoRun dials(kCappedDial, 0, counting);
    CHECK(dials.count(AnalogTextRole::VALUE_PRINT) == 1);
    CHECK(dials.count(AnalogTextRole::VALUE_ENDS) == 1);
    CHECK(ChronoRun(kCappedDial, 0, done).count(AnalogTextRole::STATE_WORD) == 1);
}

#endif // HELIX_ENABLE_SCREENSAVER
