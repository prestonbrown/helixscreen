// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "ui_screensaver.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/screensaver_manager_test_access.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "printer_state.h"
#include "screensaver_aqua.h"
#include "screensaver_canvas.h"
#include "screensaver_clock.h"
#include "screensaver_clock_reading.h"
#include "screensaver_flip_clock.h"
#include "screensaver_flip_clock_sim.h"
#include "screensaver_highfly.h"
#include "screensaver_nixie_clock_sim.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_print_colors.h"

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
using helix::ui::countdown_face;
using helix::ui::DirtyRect;
using helix::ui::FlipClockScreensaver;
using helix::ui::FlipClockSim;
using helix::ui::FlipClockState;
using helix::ui::FlipFace;
using helix::ui::FlipLayout;
using helix::ui::FlipShape;
using helix::ui::FrameTarget;
using helix::ui::kClockCountdownResyncS;
using helix::ui::kClockDriftStepMs;
using helix::ui::kClockMaxCountdownS;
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

FlipShape shape_of(std::initializer_list<uint8_t> groups) {
    FlipShape shape;
    for (const uint8_t g : groups) {
        shape.groups[shape.group_count++] = g;
    }
    return shape;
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

// Faces

TEST_CASE("the clock and countdown faces spell the time on their cards, marked AM or PM in "
          "12-hour mode",
          "[screensaver][screensaver_flip_clock]") {
    struct Row {
        FlipFace face;
        const char* cards;
        FlipShape shape;
        ClockMeridiem meridiem;
    };
    constexpr auto kNone = ClockMeridiem::NONE;
    constexpr auto kAm = ClockMeridiem::AM;
    constexpr auto kPm = ClockMeridiem::PM;
    const FlipShape time = shape_of({2, 2});
    const FlipShape h1 = shape_of({1, 2, 2});
    const FlipShape h2 = shape_of({2, 2, 2});
    const FlipShape h3 = shape_of({3, 2, 2});
    const Row rows[] = {
        {clock_face(hms(9, 5), true), "09:05", time, kNone},
        {clock_face(hms(0, 0), true), "00:00", time, kNone},
        {clock_face(hms(13, 0), true), "13:00", time, kNone},
        {clock_face(hms(23, 59, 59), true), "23:59", time, kNone},
        {clock_face(hms(0, 30), false), "12:30", time, kAm},
        {clock_face(hms(9, 42), false), " 9:42", time, kAm},
        {clock_face(hms(11, 59), false), "11:59", time, kAm},
        {clock_face(hms(12, 0), false), "12:00", time, kPm},
        {clock_face(hms(13, 7), false), " 1:07", time, kPm},
        {clock_face(hms(23, 59), false), "11:59", time, kPm},
        {countdown_face(hms(1, 2, 5)), "1:02:05", h1, kNone},
        {countdown_face(59), "0:00:59", h1, kNone},
        {countdown_face(hms(0, 45, 0)), "0:45:00", h1, kNone},
        {countdown_face(0), "0:00:00", h1, kNone},
        {countdown_face(-5), "0:00:00", h1, kNone},
        {countdown_face(hms(10, 2, 5)), "10:02:05", h2, kNone},
        {countdown_face(hms(37, 0, 1)), "37:00:01", h2, kNone},
        {countdown_face(hms(123, 4, 5)), "123:04:05", h3, kNone},
        {countdown_face(kClockMaxCountdownS), "999:59:59", h3, kNone},
        {countdown_face(kClockMaxCountdownS + 3600), "999:59:59", h3, kNone},
    };
    for (const Row& row : rows) {
        CAPTURE(row.cards);
        CHECK(cards_text(row.face) == row.cards);
        CHECK(row.face.shape == row.shape);
        CHECK(row.face.meridiem == row.meridiem);
        CHECK_FALSE(row.face.has_sub());
    }
}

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

TEST_CASE("the flip clock reads every print lifecycle state, and an idle printer's last end",
          "[screensaver][screensaver_flip_clock]") {
    using helix::PrintOutcome;
    using helix::ui::clock_print_phase;
    CHECK(clock_print_phase(PrintState::Idle, PrintOutcome::NONE) == ClockPrintPhase::NONE);
    CHECK(clock_print_phase(PrintState::Preparing, PrintOutcome::NONE) ==
          ClockPrintPhase::PREPARING);
    CHECK(clock_print_phase(PrintState::Printing, PrintOutcome::NONE) == ClockPrintPhase::PRINTING);
    CHECK(clock_print_phase(PrintState::Paused, PrintOutcome::NONE) == ClockPrintPhase::PAUSED);
    CHECK(clock_print_phase(PrintState::Complete, PrintOutcome::COMPLETE) ==
          ClockPrintPhase::COMPLETE);
    CHECK(clock_print_phase(PrintState::Cancelled, PrintOutcome::CANCELLED) ==
          ClockPrintPhase::CANCELLED);
    CHECK(clock_print_phase(PrintState::Error, PrintOutcome::ERROR) == ClockPrintPhase::FAILED);
    // A printer back on standby after a print still reports how that print ended.
    CHECK(clock_print_phase(PrintState::Idle, PrintOutcome::COMPLETE) == ClockPrintPhase::COMPLETE);
    CHECK(clock_print_phase(PrintState::Idle, PrintOutcome::CANCELLED) ==
          ClockPrintPhase::CANCELLED);
    CHECK(clock_print_phase(PrintState::Idle, PrintOutcome::ERROR) == ClockPrintPhase::FAILED);
    CHECK(clock_print_phase(PrintState::Printing, PrintOutcome::COMPLETE) ==
          ClockPrintPhase::PRINTING);
}

// Layout

TEST_CASE(
    "every face fits both screen shapes at the widest drift, small row and its AM/PM included",
    "[screensaver][screensaver_flip_clock]") {
    helix::test::SampleChecks samples;
    struct Screen {
        int32_t w;
        int32_t h;
    };
    const Screen screen = GENERATE(Screen{800, 480}, Screen{480, 800});
    struct Faces {
        FlipShape shape;
        FlipShape sub;
        ClockMeridiem meridiem = ClockMeridiem::NONE; ///< after the small row's time
    };
    // The clock; countdowns with one, two and three hour digits and the finish time and
    // percent under them; PAUSE over time left and percent; DONE over 100%; 37% over the time.
    const Faces faces = GENERATE(
        Faces{shape_of({2, 2}), shape_of({})},
        Faces{shape_of({1, 2, 2}), shape_of({1, 2, 3}), ClockMeridiem::PM},
        Faces{shape_of({2, 2, 2}), shape_of({2, 2, 4}), ClockMeridiem::PM},
        Faces{shape_of({2, 2, 2}), shape_of({2, 2, 3})},
        Faces{shape_of({3, 2, 2}), shape_of({2, 2, 4})}, Faces{shape_of({5}), shape_of({2, 2, 4})},
        Faces{shape_of({4}), shape_of({4})}, Faces{shape_of({3}), shape_of({2, 2})});
    const FlipShape& shape = faces.shape;
    const uint8_t count = shape.card_count();
    const uint8_t sub_count = faces.sub.card_count();
    CAPTURE(screen.w, screen.h, count, shape.groups[0], sub_count);

    helix::ui::ClockDrift drift;
    drift.set_range(
        helix::ui::flip_centred_bounds(screen.w, screen.h, shape, faces.sub, 1, faces.meridiem),
        screen.w, screen.h);
    const int32_t max_dx = drift.max_dx;
    const int32_t max_dy = drift.max_dy;
    CHECK(max_dx > 0);
    CHECK(max_dy > 0);
    const DirtyRect whole{0, 0, screen.w - 1, screen.h - 1};
    for (int sx : {-1, 0, 1}) {
        for (int sy : {-1, 0, 1}) {
            const FlipLayout layout = helix::ui::layout_flip_cards(
                screen.w, screen.h, shape, faces.sub, sx * max_dx, sy * max_dy, 1, faces.meridiem);
            if (faces.meridiem != ClockMeridiem::NONE) {
                const DirtyRect& box = layout.sub_meridiem_box;
                REQUIRE_FALSE(box.empty());
                CHECK(inside(box, whole));
                CHECK(inside(box, layout.bounds()));
                // Between the last time card and the first percent card, in their row.
                const size_t first_pct = count + faces.sub.groups[0] + faces.sub.groups[1];
                const DirtyRect& time = layout.cards[first_pct - 1];
                CHECK(box.x1 > time.x2);
                CHECK(box.x2 < layout.cards[first_pct].x1);
                CHECK(box.y1 >= time.y1);
                CHECK(box.y2 <= time.y2);
                // Tall enough for a legible font, wide enough for its two letters.
                CHECK(box.y2 - box.y1 + 1 >= 8);
                CHECK(box.x2 - box.x1 + 1 >= box.y2 - box.y1 + 1);
            } else {
                CHECK(layout.sub_meridiem_box.empty());
            }
            SAMPLE_REQUIRE(samples, layout.card_count == count, (sx + 1) * 100 + (sy + 1));
            SAMPLE_REQUIRE(samples, layout.sub_count == sub_count, (sx + 1) * 100 + (sy + 1));
            SAMPLE_CHECK(samples, layout.shape == shape, (sx + 1) * 100 + (sy + 1));
            SAMPLE_CHECK(samples, inside(layout.bounds(), whole), (sx + 1) * 100 + (sy + 1));
            for (size_t j = count; j < count + sub_count; j++) {
                SAMPLE_CHECK(samples, inside(layout.cards[j], whole), (sx + 1) * 100 + (sy + 1));
                // Small cards sit below the main row and are smaller than its cards.
                SAMPLE_CHECK(samples, layout.cards[j].y1 > layout.cards[count - 1].y2,
                             (sx + 1) * 100 + (sy + 1));
                SAMPLE_CHECK(samples,
                             layout.cards[j].y2 - layout.cards[j].y1 <
                                 layout.cards[0].y2 - layout.cards[0].y1,
                             (sx + 1) * 100 + (sy + 1));
                for (size_t k = j + 1; k < count + sub_count; k++) {
                    SAMPLE_CHECK_FALSE(samples, layout.cards[j].intersects(layout.cards[k]),
                                       (sx + 1) * 100 + (sy + 1));
                }
            }
            SAMPLE_CHECK(samples, inside(layout.meridiem, layout.cards[0]),
                         (sx + 1) * 100 + (sy + 1));
            for (size_t i = 0; i < count; i++) {
                SAMPLE_CHECK(samples, inside(layout.cards[i], whole), (sx + 1) * 100 + (sy + 1));
                SAMPLE_CHECK(samples,
                             layout.cards[i].x2 - layout.cards[i].x1 ==
                                 layout.cards[0].x2 - layout.cards[0].x1,
                             (sx + 1) * 100 + (sy + 1));
                SAMPLE_CHECK(samples,
                             layout.cards[i].y2 - layout.cards[i].y1 ==
                                 layout.cards[0].y2 - layout.cards[0].y1,
                             (sx + 1) * 100 + (sy + 1));
                for (size_t j = i + 1; j < count; j++) {
                    SAMPLE_CHECK_FALSE(samples, layout.cards[i].intersects(layout.cards[j]),
                                       (sx + 1) * 100 + (sy + 1));
                }
                for (size_t c = 0; c < layout.colon_count; c++) {
                    SAMPLE_CHECK_FALSE(samples, layout.cards[i].intersects(layout.colons[c]),
                                       (sx + 1) * 100 + (sy + 1));
                }
            }
            for (size_t c = 0; c < layout.colon_count; c++) {
                SAMPLE_CHECK(samples, inside(layout.colons[c], layout.bounds()),
                             (sx + 1) * 100 + (sy + 1));
            }
            SAMPLE_CHECK(samples, layout.split_top > 0, (sx + 1) * 100 + (sy + 1));
            SAMPLE_CHECK(samples, layout.split_bottom > layout.split_top,
                         (sx + 1) * 100 + (sy + 1));
        }
    }

    const FlipLayout layout =
        helix::ui::layout_flip_cards(screen.w, screen.h, shape, faces.sub, 0, 0, 1, faces.meridiem);
    // The cards take a large share of the screen; a single word across a portrait screen is
    // bound by its width.
    CHECK(layout.bounds().area() * 100 > static_cast<int64_t>(screen.w) * screen.h * 15);
    // A face with no small row centres its cards.
    if (sub_count == 0) {
        const DirtyRect b = layout.bounds();
        CHECK(std::abs((b.y1 + b.y2) - (screen.h - 1)) <= 1);
    }
    // A portrait screen puts each group on its own row with no colons; a landscape one lines
    // every card up with a colon between groups. A single group has nothing to stack.
    const bool rows = layout.cards[count - 1].y1 > layout.cards[0].y2;
    CHECK(rows == (screen.h > screen.w && shape.group_count > 1));
    CHECK(layout.main_colon_count == (rows ? 0 : shape.group_count - 1));
    // The cards of a group always share a row.
    size_t i = 0;
    for (size_t g = 0; g < shape.group_count; g++) {
        for (size_t c = 1; c < shape.groups[g]; c++) {
            SAMPLE_CHECK(samples, layout.cards[i + c].y1 == layout.cards[i].y1, i + c);
            SAMPLE_CHECK(samples, layout.cards[i + c].x1 > layout.cards[i + c - 1].x2, i + c);
        }
        i += shape.groups[g];
    }
}

TEST_CASE("the drift moves the cards once per step and stays within its range",
          "[screensaver][screensaver_flip_clock]") {
    int32_t dx = 0;
    int32_t dy = 0;
    helix::ui::clock_drift_at(0, 20, 10, dx, dy);
    CHECK(dx == 0);
    CHECK(dy == 0);
    helix::ui::clock_drift_at(kClockDriftStepMs - 1, 20, 10, dx, dy);
    CHECK(dx == 0);
    CHECK(dy == 0);
    bool moved = false;
    for (uint32_t step = 1; step < 200; step++) {
        helix::ui::clock_drift_at(step * kClockDriftStepMs, 20, 10, dx, dy);
        CHECK(std::abs(dx) <= 20);
        CHECK(std::abs(dy) <= 10);
        moved = moved || dx != 0 || dy != 0;
    }
    CHECK(moved);
}

// FlipClockSim

TEST_CASE("only the changed cards flip, repaint and end as still cards, large and small",
          "[screensaver][screensaver_flip_clock]") {
    TestFrame frame(400, 240, PixelFormat::XRGB8888);
    FlipClockSim sim;
    sim.init(frame.target, 0, clock_face(hms(10, 59), true));
    const FlipLayout layout = sim.layout();
    std::vector<std::vector<uint8_t>> before;
    for (size_t i = 0; i < layout.card_count; i++) {
        before.push_back(card_bytes(frame, layout.cards[i]));
    }
    std::vector<DirtyRect> dirty;
    const FlipFace next = clock_face(hms(11, 0), true);
    sim.step(0, frame.target, next, dirty);
    CHECK(sim.flipping());
    CHECK(sim.flip_progress(1) == 0.0f);
    sim.step(kFlipDurationMs / 4, frame.target, next, dirty);
    CHECK(sim.flip_progress(3) < 1.0f);
    // One box per flipping card, and nothing for the card that stays.
    CHECK(dirty == std::vector<DirtyRect>{layout.cards[1], layout.cards[2], layout.cards[3]});
    CHECK(sim.flip_progress(0) == 1.0f);
    CHECK(bytes_differing(card_bytes(frame, layout.cards[0]), before[0]) == 0);
    const std::vector<uint8_t> quarter = card_bytes(frame, layout.cards[3]);
    CHECK(bytes_differing(quarter, before[3]) > 0);
    sim.step(kFlipDurationMs / 2, frame.target, next, dirty);
    CHECK(bytes_differing(card_bytes(frame, layout.cards[3]), quarter) > 0);
    for (int i = 0; i < 200 && sim.flipping(); i++) {
        sim.step(33, frame.target, next, dirty);
    }
    CHECK_FALSE(sim.flipping());
    TestFrame still(400, 240, PixelFormat::XRGB8888);
    FlipClockSim fresh;
    fresh.init(still.target, 0, next);
    for (size_t i = 0; i < layout.card_count; i++) {
        CAPTURE(i);
        CHECK(bytes_differing(card_bytes(frame, layout.cards[i]),
                              card_bytes(still, layout.cards[i])) == 0);
    }

    // On the small row only the percent's last digit changes: "1:00:00" over "21:00 63%".
    FlipClockState state;
    ClockInput in = printing(hms(1, 0), 63);
    in.seconds_of_day = hms(20, 0, 0);
    in.use_24h = true;
    state.step(0, in);
    sim.init(frame.target, 0, state.face());
    REQUIRE(sim.layout().sub_count == 7);
    // Hold the countdown still so only the percent changes.
    in.print.progress_pct = 64;
    state.step(0, in);
    const FlipFace ticked = state.face();
    sim.step(0, frame.target, ticked, dirty);
    const FlipLayout row = sim.layout();
    const size_t sub0 = row.card_count;
    const size_t last = sub0 + 5; // the percent's units
    // The percent stands apart from the time: a wider gap than the one the colon sits in.
    const int32_t colon_gap = row.cards[sub0 + 2].x1 - row.cards[sub0 + 1].x2;
    const int32_t apart_gap = row.cards[sub0 + 4].x1 - row.cards[sub0 + 3].x2;
    CHECK(apart_gap > colon_gap * 3 / 2);
    for (size_t i = 0; i < sub0 + row.sub_count; i++) {
        CAPTURE(i);
        CHECK((sim.flip_progress(i) < 1.0f) == (i == last));
    }
    CHECK(sim.flip_progress(helix::ui::kFlipMaxCards + helix::ui::kFlipMaxSubCards) == 1.0f);
    sim.step(kFlipDurationMs / 4, frame.target, ticked, dirty);
    CHECK(dirty == std::vector<DirtyRect>{row.cards[last]});
    sim.step(kFlipDurationMs, frame.target, ticked, dirty);
    CHECK_FALSE(sim.flipping());
}

namespace {

/// The values card `i` shows while `sim` steps toward `face` in `dt`-ms frames until it rests,
/// each once in order, and how long that took. A run with no drift step in it redraws only
/// the moving cards' own boxes.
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
            CHECK((!drift_free || std::find(cards.begin(), cards.end(), box) != cards.end()));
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

TEST_CASE("between changes a frame writes nothing", "[screensaver][screensaver_flip_clock]") {
    TestFrame frame(400, 240, PixelFormat::RGB565);
    FlipClockSim sim;
    const FlipFace face = clock_face(hms(7, 30), false);
    sim.init(frame.target, 0, face);
    std::vector<DirtyRect> dirty;
    const std::vector<uint8_t> before = frame.bytes;
    for (int i = 0; i < 100; i++) {
        sim.step(16, frame.target, face, dirty);
        CHECK(dirty.empty());
    }
    CHECK(bytes_differing(frame.bytes, before) == 0);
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

TEST_CASE("small cards flip only where their character changes",
          "[screensaver][screensaver_flip_clock]") {
    TestFrame frame(800, 480, PixelFormat::XRGB8888);
    FlipClockSim sim;
    FlipClockState state;
    ClockInput in = printing(hms(1, 0), 63);
    in.seconds_of_day = hms(20, 0, 0);
    in.use_24h = true;
    state.step(0, in);
    sim.init(frame.target, 0, state.face());
    REQUIRE(sim.layout().sub_count == 7);

    // The percent stands apart from the time: a wider gap than the one the colon sits in.
    const FlipLayout& row = sim.layout();
    const size_t sub0 = row.card_count;
    const int32_t colon_gap = row.cards[sub0 + 2].x1 - row.cards[sub0 + 1].x2;
    const int32_t apart_gap = row.cards[sub0 + 4].x1 - row.cards[sub0 + 3].x2;
    CHECK(apart_gap > colon_gap * 3 / 2);

    // Hold the countdown still so only the percent changes.
    in.print.progress_pct = 64;
    std::vector<DirtyRect> dirty;
    state.step(0, in);
    sim.step(0, frame.target, state.face(), dirty);
    REQUIRE(dirty.size() == 1);
    // "21:00 64%": the units card of the percent, the sixth small card.
    const FlipLayout& layout = sim.layout();
    CHECK(dirty[0] == layout.cards[layout.card_count + 5]);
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
