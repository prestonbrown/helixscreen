// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_manager_test_access.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_aqua.h"
#include "screensaver_clock_reading.h"
#include "screensaver_flip_clock.h"
#include "screensaver_flip_clock_sim.h"
#include "screensaver_highfly.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::bytes_differing;
using helix::test::diff_against;
using helix::test::FrameDiff;
using helix::test::hms;
using helix::test::TestFrame;
using helix::ui::clock_face;
using helix::ui::ClockInput;
using helix::ui::ClockMeridiem;
using helix::ui::ClockMode;
using helix::ui::ClockPrintPhase;
using helix::ui::DirtyRect;
using helix::ui::FlipClockScreensaver;
using helix::ui::FlipClockSim;
using helix::ui::FlipClockState;
using helix::ui::FlipFace;
using helix::ui::FlipLayout;
using helix::ui::FrameTarget;
using helix::ui::kClockCountdownResyncS;
using helix::ui::kClockDriftStepMs;
using helix::ui::kFlipClockLevelCount;
using helix::ui::kFlipClockLevels;
using helix::ui::kFlipDurationMs;
using helix::ui::PixelFormat;
using helix::ui::PixelWriter;
using helix::ui::Rgb;
using helix::ui::SaverTestAccess;

namespace {

/// One character per card, a blank card as a space, groups joined with ':'.
std::string cards_text(const FlipFace& face) {
    std::string out;
    size_t i = 0;
    for (size_t g = 0; g < face.shape.group_count; g++) {
        if (g > 0) {
            out += ':';
        }
        for (size_t c = 0; c < face.shape.groups[g]; c++, i++) {
            out += face.cards[i].digit == '\0' ? ' ' : face.cards[i].digit;
        }
    }
    return out;
}

/// The small row the same way, a colon after the first `sub_colons` groups and a space after
/// the rest.
std::string sub_text(const FlipFace& face) {
    std::string out;
    size_t i = 0;
    for (size_t g = 0; g < face.sub_shape.group_count; g++) {
        if (g > 0) {
            out += g <= face.sub_colons ? ':' : ' ';
        }
        for (size_t c = 0; c < face.sub_shape.groups[g]; c++, i++) {
            out += face.sub[i].digit == '\0' ? ' ' : face.sub[i].digit;
        }
    }
    return out;
}

ClockInput printing(int32_t remaining_s, int32_t progress = 40) {
    ClockInput in;
    in.seconds_of_day = hms(14, 0);
    in.print.phase = ClockPrintPhase::PRINTING;
    in.print.remaining_s = remaining_s;
    in.print.progress_pct = progress;
    return in;
}

std::vector<uint8_t> card_bytes(const TestFrame& frame, const DirtyRect& box) {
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

/// The clock reading of the saver the manager runs, which must be a `Saver` of `type`, after
/// advancing it `advance_ms`.
template <typename Saver>
helix::ui::ClockReading active_clock_reading(ScreensaverType type, uint32_t advance_ms = 0) {
    helix::ui::SaverBase* saver =
        helix::ScreensaverManagerTestAccess::active(ScreensaverManager::instance());
    REQUIRE(saver != nullptr);
    REQUIRE(saver->type() == type);
    if (advance_ms > 0) {
        advance_saver(*saver, advance_ms);
    }
    return static_cast<Saver*>(saver)->clock().reading();
}

/// Pixels inside `box` of the saver's canvas brighter than the black background.
template <typename Saver> size_t lit_text_in(Saver& ss, const DirtyRect& box) {
    const FrameTarget frame =
        helix::test::frame_of(lv_canvas_get_draw_buf(SaverTestAccess::canvas(ss)));
    const PixelWriter writer(frame);
    size_t lit = 0;
    for (int32_t y = box.y1; y <= box.y2; y++) {
        for (int32_t x = box.x1; x <= box.x2; x++) {
            lit += writer.get(x, y).g > 60 ? 1 : 0;
        }
    }
    return lit;
}

} // namespace

// FlipClockState

TEST_CASE("the cards show the time or how the print stands, with its details on the small row",
          "[screensaver][screensaver_flip_clock]") {
    using Phase = ClockPrintPhase;
    constexpr auto kNone = ClockMeridiem::NONE;
    constexpr auto kAm = ClockMeridiem::AM;
    constexpr auto kPm = ClockMeridiem::PM;
    const std::string pause(1, helix::ui::kGlyphPause), check(1, helix::ui::kGlyphCheck),
        cross(1, helix::ui::kGlyphCross), square(1, helix::ui::kGlyphSquare);
    struct Row {
        const char* name;
        bool ran; ///< a running print was on the cards first
        Phase phase;
        int32_t remaining;
        int32_t pct;
        int32_t now;
        bool h24;
        std::string cards;
        std::string other; ///< the cards where the states are not spelled out
        std::string sub;
        ClockMode mode;
        ClockMeridiem meridiem;
        ClockMeridiem sub_meridiem;
    };
    const int32_t evening = hms(20, 40);
    const int32_t noon = hms(11, 50);
    // 20:40 + 1:12 = 21:52; 8:40 PM + 1:12 = 9:52.
    const Row rows[] = {
        {"idle 24h", false, Phase::NONE, -1, 0, evening, true, "20:40", "20:40", "",
         ClockMode::CLOCK, kNone, kNone},
        {"idle 12h", false, Phase::NONE, -1, 0, evening, false, " 8:40", " 8:40", "",
         ClockMode::CLOCK, kPm, kNone},
        {"preparing", false, Phase::PREPARING, -1, 0, evening, true, "0%", "0%", "20:40",
         ClockMode::PROGRESS, kNone, kNone},
        {"preparing, estimate", false, Phase::PREPARING, 600, 0, evening, true, "0:10:00",
         "0:10:00", "20:50 0%", ClockMode::COUNTDOWN, kNone, kNone},
        {"printing, no estimate", false, Phase::PRINTING, -1, 37, evening, true, "37%", "37%",
         "20:40", ClockMode::PROGRESS, kNone, kNone},
        {"countdown 24h", false, Phase::PRINTING, hms(1, 12), 63, evening, true, "1:12:00",
         "1:12:00", "21:52 63%", ClockMode::COUNTDOWN, kNone, kNone},
        {"countdown 12h", false, Phase::PRINTING, hms(1, 12), 63, evening, false, "1:12:00",
         "1:12:00", "9:52 63%", ClockMode::COUNTDOWN, kNone, kPm},
        {"past midnight", false, Phase::PRINTING, hms(0, 30), 40, hms(23, 50), true, "0:30:00",
         "0:30:00", "00:20 40%", ClockMode::COUNTDOWN, kNone, kNone},
        {"finish past noon", false, Phase::PRINTING, hms(0, 30), 40, noon, false, "0:30:00",
         "0:30:00", "12:20 40%", ClockMode::COUNTDOWN, kNone, kPm},
        {"no estimate before noon", false, Phase::PRINTING, -1, 40, noon, false, "40%", "40%",
         "11:50", ClockMode::PROGRESS, kNone, kAm},
        // Letter faces and time left carry no AM/PM.
        {"paused", true, Phase::PAUSED, hms(1, 12), 63, evening, false, "PAUSE", pause, "1:12 63%",
         ClockMode::PAUSED, kNone, kNone},
        {"done", true, Phase::COMPLETE, 0, 100, evening, false, "DONE", check, "100%",
         ClockMode::DONE, kNone, kNone},
        {"failed", true, Phase::FAILED, 0, 41, evening, false, "FAIL", cross, "41%",
         ClockMode::FAILED, kNone, kNone},
        {"cancelled", true, Phase::CANCELLED, 0, 72, evening, false, "STOP", square, "72%",
         ClockMode::CANCELLED, kNone, kNone},
    };
    for (const Row& r : rows) {
        CAPTURE(r.name);
        const auto face_for = [&r](bool spell) {
            FlipClockState state;
            ClockInput in = printing(hms(1, 12), r.pct);
            in.seconds_of_day = r.now;
            in.use_24h = r.h24;
            in.spell_states = spell;
            if (r.ran) {
                state.step(16, in);
            }
            in.print.phase = r.phase;
            in.print.remaining_s = r.remaining;
            state.step(16, in);
            return state.face();
        };
        const FlipFace face = face_for(true);
        CHECK(cards_text(face) == r.cards);
        CHECK(sub_text(face) == r.sub);
        CHECK(face.mode == r.mode);
        CHECK(face.meridiem == r.meridiem);
        CHECK(face.sub_meridiem == r.sub_meridiem);
        const FlipFace symbols = face_for(false);
        CHECK(cards_text(symbols) == r.other);
        CHECK(sub_text(symbols) == r.sub);
        CHECK(symbols.sub_colons == face.sub_colons);
        CHECK(symbols.mode == r.mode);
    }
}

TEST_CASE("one print through the state: it ticks, freezes while paused and holds its end until "
          "idle",
          "[screensaver][screensaver_flip_clock]") {
    FlipClockState state;
    ClockInput in = printing(1000);
    in.use_24h = true;
    state.step(16, in);
    REQUIRE(state.countdown_s() == 1000);
    // The estimate holds still while the seconds pass: the cards still tick.
    state.step(1000, in);
    CHECK(state.countdown_s() == 999);
    state.step(2000, in);
    CHECK(state.countdown_s() == 997);
    // An estimate a few seconds above the running count never flips it backwards.
    in.print.remaining_s = 997 + kClockCountdownResyncS;
    state.step(0, in);
    CHECK(state.countdown_s() == 997);
    // A real re-estimate resets it, up or down.
    in.print.remaining_s = 1500;
    state.step(0, in);
    CHECK(state.countdown_s() == 1500);
    in.print.remaining_s = 400;
    state.step(0, in);
    CHECK(state.countdown_s() == 400);

    in.print.phase = ClockPrintPhase::PAUSED;
    state.step(16, in);
    CHECK(state.mode() == ClockMode::PAUSED);
    for (int i = 0; i < 300; i++) {
        state.step(1000, in);
    }
    CHECK(state.countdown_s() == 400);
    in.print.phase = ClockPrintPhase::PRINTING;
    state.step(0, in);
    CHECK(state.mode() == ClockMode::COUNTDOWN);
    state.step(1000, in);
    CHECK(state.countdown_s() == 399);
    // It never counts below zero.
    in.print.remaining_s = 2;
    state.step(0, in);
    state.step(5000, in);
    CHECK(state.countdown_s() == 0);

    struct End {
        ClockPrintPhase phase;
        ClockMode mode;
    };
    for (const End end : {End{ClockPrintPhase::COMPLETE, ClockMode::DONE},
                          End{ClockPrintPhase::FAILED, ClockMode::FAILED},
                          End{ClockPrintPhase::CANCELLED, ClockMode::CANCELLED}}) {
        CAPTURE(static_cast<int>(end.phase));
        in.print.phase = ClockPrintPhase::PRINTING;
        in.print.remaining_s = 30;
        state.step(16, in);
        in.print.phase = end.phase;
        in.print.remaining_s = 0;
        state.step(16, in);
        CHECK(state.mode() == end.mode);
        state.step(3600 * 1000, in);
        CHECK(state.mode() == end.mode);
        in.print.phase = ClockPrintPhase::NONE;
        in.print.remaining_s = -1;
        state.step(16, in);
        CHECK(state.mode() == ClockMode::CLOCK);
        CHECK(cards_text(state.face()) == "14:00");
    }
}

// FlipClockSim

namespace {

/// The values card `i` shows while `sim` steps toward `face` in `dt`-ms frames until it rests,
/// each once in order, and how long that took. A run with no drift step in it redraws only
/// inside the moving cards' own boxes.
struct FlipRun {
    std::string values;
    uint32_t ms = 0;
    uint32_t last_flip_ms = 0; ///< from landing on the final value to rest
};
FlipRun run_card(FlipClockSim& sim, TestFrame& frame, const FlipFace& face, size_t i,
                 uint32_t dt = 5, bool drift_free = true) {
    FlipRun run;
    run.values += sim.shown(i).digit;
    std::vector<DirtyRect> dirty;
    sim.step(0, frame.target, face, dirty);
    do {
        const char c = sim.shown(i).digit;
        if (run.values.empty() || run.values.back() != c) {
            run.values += c;
            run.last_flip_ms = 0;
        }
        sim.step(dt, frame.target, face, dirty);
        run.ms += dt;
        run.last_flip_ms += dt;
        const auto& cards = sim.layout().cards;
        for (const DirtyRect& box : dirty) {
            CHECK(
                (!drift_free || std::any_of(cards.begin(), cards.end(), [&box](const DirtyRect& c) {
                    return helix::test::contains(c, box);
                })));
        }
    } while (sim.flipping() && run.ms < 5000);
    return run;
}

} // namespace

TEST_CASE("a card's drum turns forward through every value between, wrapping",
          "[screensaver][screensaver_flip_clock]") {
    using helix::ui::flip_drum_next;
    using helix::ui::flip_drum_steps;
    const auto path = [](char from, char to) {
        std::string out;
        for (char c = from; c != to && out.size() < 12;) {
            c = flip_drum_next(c, to);
            out += c;
        }
        return out;
    };
    CHECK(path('2', '9') == "3456789");
    CHECK(path('8', '1') == "901");
    CHECK(path('\0', '3') == "0123");
    // One step back is a countdown's tick, and letters and blanks have no drum.
    CHECK(path('5', '4') == "4");
    CHECK(path('0', '9') == "9");
    CHECK(path('9', 'D') == "D");
    CHECK(path('7', '\0') == std::string(1, '\0'));
    CHECK(flip_drum_steps('2', '9') == 7);
    CHECK(flip_drum_steps('4', '4') == 0);
    // Quick flips through the run, a full one to settle, and never over the cap.
    CHECK(helix::ui::flip_step_ms(1) == kFlipDurationMs);
    for (int steps = 2; steps <= 10; steps++) {
        CAPTURE(steps);
        CHECK(helix::ui::flip_step_ms(steps) <= helix::ui::kFlipRunStepMs);
        CHECK((steps - 1) * helix::ui::flip_step_ms(steps) + kFlipDurationMs <=
              helix::ui::kFlipRunMaxMs);
    }
}

TEST_CASE("a card more than one step away runs through the values between, then settles",
          "[screensaver][screensaver_flip_clock]") {
    TestFrame frame(400, 240, PixelFormat::XRGB8888);
    FlipClockSim sim;
    SECTION("each value between is shown in order") {
        struct Row {
            int32_t from_minute, to_minute;
            std::string values; ///< what the minutes' units card shows
        };
        // 8 to 1 wraps through 9 and 0; one step is one ordinary flip.
        for (const Row& row : {Row{2, 9, "23456789"}, Row{58, 51, "8901"}, Row{8, 9, "89"}}) {
            CAPTURE(row.values);
            sim.init(frame.target, 0, clock_face(hms(10, row.from_minute), true));
            const FlipRun run = run_card(sim, frame, clock_face(hms(10, row.to_minute), true), 3);
            CHECK(run.values == row.values);
            CHECK(run.ms <= 1100);
            // The quick flips, then a full one into the value.
            CHECK(run.last_flip_ms >= kFlipDurationMs);
            const auto quick = static_cast<uint32_t>(row.values.size() - 2);
            CHECK(run.ms - run.last_flip_ms <= quick * helix::ui::kFlipRunStepMs + 5);
        }
    }
    SECTION("a new value mid-run carries on forward from where the drum is") {
        sim.init(frame.target, 0, clock_face(hms(10, 2), true));
        std::vector<DirtyRect> dirty;
        const FlipFace first = clock_face(hms(10, 9), true);
        sim.step(0, frame.target, first, dirty);
        for (int i = 0; i < 400 && sim.shown(3).digit != '5'; i++) {
            sim.step(5, frame.target, first, dirty);
        }
        REQUIRE(sim.shown(3).digit == '5');
        const FlipRun run = run_card(sim, frame, clock_face(hms(10, 3), true), 3);
        CHECK(run.values == "567890123");
    }
    SECTION("a new value the drum is already turning to ends the run there") {
        sim.init(frame.target, 0, clock_face(hms(10, 2), true));
        std::vector<DirtyRect> dirty;
        const FlipFace first = clock_face(hms(10, 9), true);
        sim.step(0, frame.target, first, dirty);
        for (int i = 0; i < 400 && sim.shown(3).digit != '5'; i++) {
            sim.step(5, frame.target, first, dirty);
        }
        REQUIRE(sim.flip_progress(3) < 1.0f);
        const FlipFace five = clock_face(hms(10, 5), true);
        const FlipRun run = run_card(sim, frame, five, 3);
        CHECK(run.values == "5");
        CHECK(run.ms <= helix::ui::kFlipRunStepMs + 5);
        TestFrame rest_frame(400, 240, PixelFormat::XRGB8888);
        FlipClockSim rest;
        rest.init(rest_frame.target, 0, five);
        CHECK(bytes_differing(card_bytes(frame, sim.layout().cards[3]),
                              card_bytes(rest_frame, rest.layout().cards[3])) == 0);
    }
    SECTION("a drift step mid-run does not cut the run short") {
        const FlipFace two = clock_face(hms(10, 2), true);
        const FlipFace nine = clock_face(hms(10, 9), true);
        sim.init(frame.target, 0, two);
        std::vector<DirtyRect> dirty;
        uint32_t elapsed = 0;
        bool drifted = false;
        // Each run starts 200 ms before a drift step, until a step moves the cards.
        for (uint32_t minute = 1; minute < 30 && !drifted; minute++) {
            const bool up = minute % 2 == 1;
            sim.step(minute * kClockDriftStepMs - 200 - elapsed, frame.target, up ? two : nine,
                     dirty);
            const DirtyRect before = sim.layout().cards[3];
            const FlipRun run = run_card(sim, frame, up ? nine : two, 3, 5, false);
            elapsed = minute * kClockDriftStepMs - 200 + run.ms;
            drifted = !(sim.layout().cards[3] == before);
            if (drifted) {
                CHECK(run.values == (up ? "23456789" : "9012"));
            }
        }
        CHECK(drifted);
    }
    SECTION("a level that does not animate goes straight to the value") {
        sim.init(frame.target, kFlipClockLevelCount - 1, clock_face(hms(10, 2), true));
        std::vector<DirtyRect> dirty;
        sim.step(0, frame.target, clock_face(hms(10, 9), true), dirty);
        CHECK(sim.shown(3).digit == '9');
        CHECK_FALSE(sim.flipping());
    }
}

TEST_CASE("a level that does not animate swaps the digits at once",
          "[screensaver][screensaver_flip_clock]") {
    REQUIRE_FALSE(kFlipClockLevels[kFlipClockLevelCount - 1].animate);
    TestFrame frame(400, 240, PixelFormat::XRGB8888);
    FlipClockSim sim;
    sim.init(frame.target, kFlipClockLevelCount - 1, clock_face(hms(10, 8), true));
    std::vector<DirtyRect> dirty;
    sim.step(0, frame.target, clock_face(hms(10, 9), true), dirty);
    CHECK_FALSE(sim.flipping());
    CHECK(dirty.size() == 1);

    SECTION("and a level request mid-flip finishes the flip") {
        sim.request_level(0);
        sim.step(0, frame.target, clock_face(hms(10, 10), true), dirty);
        REQUIRE(sim.flipping());
        sim.request_level(kFlipClockLevelCount - 1);
        sim.step(0, frame.target, clock_face(hms(10, 10), true), dirty);
        CHECK_FALSE(sim.flipping());
        CHECK(sim.level() == kFlipClockLevelCount - 1);
    }
}

// [slow]: 2,000 frames in each format, each diffed pixel by pixel.
TEST_CASE("every pixel a flip clock frame changes lies in one of its dirty boxes",
          "[screensaver][screensaver_flip_clock][slow]") {
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    CAPTURE(static_cast<int>(format));
    TestFrame frame(480, 272, format);
    FlipClockSim sim;
    FlipClockState state;
    ClockInput in;
    in.seconds_of_day = hms(9, 59, 58);
    state.step(0, in);
    sim.init(frame.target, 0, state.face());

    std::vector<DirtyRect> dirty;
    size_t changed = 0;
    size_t uncovered = 0;
    ClockMeridiem marker = ClockMeridiem::NONE;
    bool turned = false;
    // Clock flips, a print starting (three cards), seconds ticking, the finish time passing
    // noon, a pause, the end, and drift steps along the way.
    for (int i = 0; i < 2000; i++) {
        if (i == 400) {
            in.print.phase = ClockPrintPhase::PRINTING;
            in.print.remaining_s = hms(0, 1, 5);
        }
        if (i == 700) {
            in.seconds_of_day = hms(11, 59, 30);
        }
        if (i == 900) {
            in.print.phase = ClockPrintPhase::PAUSED;
        }
        if (i == 1000) {
            in.print.phase = ClockPrintPhase::PRINTING;
        }
        if (i == 1500) {
            in.print.phase = ClockPrintPhase::COMPLETE;
            in.print.remaining_s = 0;
        }
        in.seconds_of_day = (in.seconds_of_day + (i % 3 == 0 ? 1 : 0)) % 86400;
        // The percent on the small row ticks while the big cards fold.
        in.print.progress_pct = 40 + i / 150;
        const uint32_t dt = i % 50 == 0 ? kClockDriftStepMs / 4 : 33;
        state.step(dt, in);
        const std::vector<uint8_t> before = frame.bytes;
        sim.step(dt, frame.target, state.face(), dirty);
        const FrameDiff diff = diff_against(before, frame, dirty);
        changed += diff.changed;
        uncovered += diff.uncovered;
        const ClockMeridiem now = sim.layout().sub_meridiem;
        if (marker == ClockMeridiem::AM && now == ClockMeridiem::PM) {
            const DirtyRect box = sim.layout().sub_meridiem_box;
            turned = std::any_of(dirty.begin(), dirty.end(),
                                 [&box](const DirtyRect& d) { return inside(box, d); });
        }
        marker = now;
    }
    CHECK(turned);
    REQUIRE(changed > 0);
    CHECK(uncovered == 0);
    CHECK(frame.padding_intact());
}

// FlipClockScreensaver

TEST_CASE_METHOD(LVGLTestFixture,
                 "the flip clock saver counts down a print and returns to whole cards after it",
                 "[screensaver][screensaver_flip_clock]") {
    FlipClockScreensaver ss;
    ScreensaverStopOnExit<FlipClockScreensaver> stop_on_exit{ss};
    ClockInput reported = printing(hms(1, 0, 0), 50);
    ss.set_input_source([&reported] { return reported; });
    ss.start();
    REQUIRE(ss.is_active());
    CHECK(ss.clock().mode() == ClockMode::COUNTDOWN);
    CHECK(cards_text(ss.clock().face()) == "1:00:00");
    // The 3:00 PM finish time is marked on the screen.
    CHECK(lit_text_in(ss, ss.sim().layout().sub_meridiem_box) > 0);

    reported.print.phase = ClockPrintPhase::PAUSED;
    advance_saver(ss, 33);
    CHECK(ss.clock().mode() == ClockMode::PAUSED);

    // The clock that follows a finished print shows whole cards where the small row was.
    reported.print.phase = ClockPrintPhase::COMPLETE;
    advance_saver(ss, 500);
    REQUIRE(ss.clock().mode() == ClockMode::DONE);
    reported.print.phase = ClockPrintPhase::NONE;
    advance_saver(ss, 500);
    REQUIRE(ss.clock().mode() == ClockMode::CLOCK);

    // Every card pixel off the split line and clear of the rounded corners is card or digit,
    // never the black background.
    const FrameTarget frame =
        helix::test::frame_of(lv_canvas_get_draw_buf(SaverTestAccess::canvas(ss)));
    const PixelWriter writer(frame);
    const FlipLayout& layout = ss.sim().layout();
    REQUIRE(layout.sub_count == 0);
    size_t black = 0;
    for (size_t i = 0; i < layout.card_count; i++) {
        const DirtyRect& card = layout.cards[i];
        for (int32_t y = card.y1 + layout.corner; y <= card.y2 - layout.corner; y++) {
            const int32_t row = y - card.y1;
            if (row >= layout.split_top && row < layout.split_bottom) {
                continue;
            }
            for (int32_t x = card.x1 + layout.corner; x <= card.x2 - layout.corner; x++) {
                const Rgb c = writer.get(x, y);
                black += c.r == 0 && c.g == 0 && c.b == 0 ? 1 : 0;
            }
        }
    }
    CHECK(black == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "the manager feeds every clock saver the print its host reports",
                 "[screensaver][screensaver_flip_clock]") {
    helix::ScopedGateEnv gate_env;
    auto& mgr = ScreensaverManager::instance();
    helix::ui::SaverHost host;
    host.print_status = [] {
        return helix::ui::ClockPrint{ClockPrintPhase::PRINTING, hms(1, 0, 0), 50};
    };
    // A host that does not say reads as spelling the states.
    mgr.set_host(host);
    mgr.start(ScreensaverType::FLIP_CLOCK);
    CHECK(active_clock_reading<FlipClockScreensaver>(ScreensaverType::FLIP_CLOCK).spell_states);
    mgr.stop();

    host.spell_states = [] { return false; };
    mgr.set_host(host);
    mgr.start(ScreensaverType::FLIP_CLOCK);
    const helix::ui::ClockReading flip =
        active_clock_reading<FlipClockScreensaver>(ScreensaverType::FLIP_CLOCK);
    CHECK(flip.mode == ClockMode::COUNTDOWN);
    CHECK_FALSE(flip.spell_states);
    mgr.start(ScreensaverType::AQUA);
    CHECK(active_clock_reading<helix::ui::AquaScreensaver>(ScreensaverType::AQUA).mode ==
          ClockMode::COUNTDOWN);
    mgr.start(ScreensaverType::HIGHFLY);
    CHECK(active_clock_reading<helix::ui::HighFlyScreensaver>(ScreensaverType::HIGHFLY).mode ==
          ClockMode::COUNTDOWN);
    mgr.stop();
    mgr.set_host({});
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a print that ends while no saver runs shows its end when a saver starts",
                 "[screensaver][screensaver_flip_clock]") {
    helix::ScopedGateEnv gate_env;
    auto& mgr = ScreensaverManager::instance();
    uint64_t wall_ns = 0;
    helix::ScopedScriptedCpuClock clock(mgr,
                                        [&wall_ns] { return helix::ui::CpuSample{0, wall_ns}; });
    ClockPrintPhase phase = ClockPrintPhase::PRINTING;
    uint32_t inactive_ms = 0;
    helix::ui::SaverHost host;
    host.print_status = [&phase] { return helix::ui::ClockPrint{phase, -1, 80}; };
    host.inactive_ms = [&inactive_ms] { return inactive_ms; };
    mgr.set_host(host);
    const auto tick_minutes = [&](int minutes) {
        for (int i = 0; i < minutes; i++) {
            wall_ns += 60ULL * 1000 * 1000 * 1000;
            inactive_ms += 60000;
            lv_tick_inc(60000);
            mgr.on_idle_check_tick();
        }
    };

    tick_minutes(2);
    phase = ClockPrintPhase::COMPLETE;
    tick_minutes(10);
    mgr.start(ScreensaverType::FLIP_CLOCK);
    CHECK(active_clock_reading<FlipClockScreensaver>(ScreensaverType::FLIP_CLOCK).mode ==
          ClockMode::DONE);

    // A touch after the end acknowledges it: the next saver shows the clock.
    mgr.stop(helix::SaverRunEnd::TOUCH);
    inactive_ms = 0;
    tick_minutes(1);
    mgr.start(ScreensaverType::FLIP_CLOCK);
    CHECK(active_clock_reading<FlipClockScreensaver>(ScreensaverType::FLIP_CLOCK).mode ==
          ClockMode::CLOCK);
    mgr.stop();
    mgr.set_host({});
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a print's end reaches a running saver at once, with the progress it reached",
                 "[screensaver][screensaver_flip_clock]") {
    helix::ScopedGateEnv gate_env;
    auto& mgr = ScreensaverManager::instance();
    helix::ui::ClockPrint status{ClockPrintPhase::PRINTING, hms(0, 30), 64};
    helix::ui::SaverHost host;
    host.print_status = [&status] { return status; };
    host.inactive_ms = [] { return 3600000u; };
    mgr.set_host(host);
    mgr.start(ScreensaverType::FLIP_CLOCK);
    REQUIRE(active_clock_reading<FlipClockScreensaver>(ScreensaverType::FLIP_CLOCK).mode ==
            ClockMode::COUNTDOWN);

    // The host reports the end, its progress already reset; no idle-check tick has run.
    status = {ClockPrintPhase::CANCELLED, -1, 0};
    const helix::ui::ClockReading r =
        active_clock_reading<FlipClockScreensaver>(ScreensaverType::FLIP_CLOCK, 33);
    CHECK(r.mode == ClockMode::CANCELLED);
    CHECK(r.progress_pct == 64);
    mgr.stop();
    mgr.set_host({});
}

#endif // HELIX_ENABLE_SCREENSAVER
