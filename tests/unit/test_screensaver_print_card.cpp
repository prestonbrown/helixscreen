// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "screensaver_base.h"
#include "screensaver_clock_reading.h"
#include "screensaver_pixel_writer.h"
#include "screensaver_print_card.h"
#include "screensaver_print_colors.h"
#include "screensaver_starfield.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::bytes_differing;
using helix::test::TestFrame;
using helix::ui::ClockMode;
using helix::ui::PixelFormat;
using helix::ui::PixelWriter;
using helix::ui::print_card_text;
using helix::ui::PrintCardFace;
using helix::ui::PrintCardLayout;
using helix::ui::PrintCardPainter;
using helix::ui::Rgb;

namespace {

/// The card painted for `face` at 800x480, as raw bytes.
std::vector<uint8_t> card_bytes(PixelFormat format, const PrintCardFace& face) {
    const PrintCardLayout layout = helix::ui::layout_print_card(800, 480);
    PrintCardPainter painter;
    painter.init(layout);
    TestFrame frame(static_cast<uint32_t>(layout.w), static_cast<uint32_t>(layout.h), format);
    painter.draw(frame.target, face);
    return frame.bytes;
}

/// Pixels of the card for `face` exactly `colour` as `format` stores it.
size_t pixels_of(PixelFormat format, const PrintCardFace& face, Rgb colour) {
    const PrintCardLayout layout = helix::ui::layout_print_card(800, 480);
    PrintCardPainter painter;
    painter.init(layout);
    TestFrame frame(static_cast<uint32_t>(layout.w), static_cast<uint32_t>(layout.h), format);
    painter.draw(frame.target, face);
    const PixelWriter writer(frame.target);
    TestFrame probe(1, 1, format);
    PixelWriter(probe.target).put(0, 0, colour);
    const Rgb stored = PixelWriter(probe.target).get(0, 0);
    size_t n = 0;
    for (int32_t y = 0; y < layout.h; y++) {
        for (int32_t x = 0; x < layout.w; x++) {
            n += writer.get(x, y) == stored ? 1 : 0;
        }
    }
    return n;
}

PrintCardFace face_of(ClockMode mode, int32_t pct, int32_t countdown_s = 0) {
    PrintCardFace f;
    f.mode = mode;
    f.progress_pct = pct;
    f.countdown_s = countdown_s;
    f.has_countdown = countdown_s > 0;
    return f;
}

} // namespace

TEST_CASE("each print state has its colour, ring fill and end mark",
          "[screensaver][screensaver_print_card]") {
    using helix::ui::print_state_color;
    const Rgb accent = PrintCardPainter::kAccent;
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    CAPTURE(static_cast<int>(format));

    struct Row {
        const char* name;
        ClockMode mode;
        Rgb colour;
    };
    const Row rows[] = {
        {"paused", ClockMode::PAUSED, helix::ui::kPrintPaused},
        {"done", ClockMode::DONE, helix::ui::kPrintDone},
        {"failed", ClockMode::FAILED, helix::ui::kPrintFailed},
        {"cancelled", ClockMode::CANCELLED, helix::ui::kPrintFailed},
        {"countdown", ClockMode::COUNTDOWN, accent},
        {"progress", ClockMode::PROGRESS, accent},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(print_state_color(row.mode, accent) == row.colour);
        CHECK(pixels_of(format, face_of(row.mode, 50, 600), row.colour) > 100);
    }
    CHECK(print_state_color(ClockMode::CLOCK, accent) == accent);

    const Rgb colours[] = {helix::ui::kPrintPaused, helix::ui::kPrintDone, helix::ui::kPrintFailed,
                           accent};
    for (size_t i = 0; i < 4; i++) {
        for (size_t j = i + 1; j < 4; j++) {
            CAPTURE(i, j);
            CHECK(PixelWriter::pack(colours[i], PixelFormat::RGB565) !=
                  PixelWriter::pack(colours[j], PixelFormat::RGB565));
        }
    }

    const size_t none = pixels_of(format, face_of(ClockMode::COUNTDOWN, 0, 600), accent);
    const size_t half = pixels_of(format, face_of(ClockMode::COUNTDOWN, 50, 600), accent);
    const size_t most = pixels_of(format, face_of(ClockMode::COUNTDOWN, 90, 600), accent);
    CHECK(none == 0);
    CHECK(most > half);
    CHECK(pixels_of(format, face_of(ClockMode::PAUSED, 50, 600), accent) == 0);

    const auto done = card_bytes(format, face_of(ClockMode::DONE, 100));
    const auto failed = card_bytes(format, face_of(ClockMode::FAILED, 100));
    const auto cancelled = card_bytes(format, face_of(ClockMode::CANCELLED, 100));
    CHECK(bytes_differing(done, failed) > 0);
    CHECK(bytes_differing(failed, cancelled) > 0);
    CHECK(bytes_differing(done, cancelled) > 0);
}

TEST_CASE("the card shows hours and minutes left, minutes under an hour, and percent without an "
          "estimate",
          "[screensaver][screensaver_print_card]") {
    struct Row {
        ClockMode mode;
        int32_t pct;
        int32_t left_s;
        const char* text;
    };
    const Row rows[] = {
        {ClockMode::COUNTDOWN, 10, 3725, "1h02"}, {ClockMode::COUNTDOWN, 10, 59, "1m"},
        {ClockMode::COUNTDOWN, 10, 1325, "23m"},  {ClockMode::COUNTDOWN, 10, 999 * 3600, "99h59"},
        {ClockMode::PROGRESS, 63, 0, "63%"},      {ClockMode::PAUSED, 63, 125, "3m"},
        {ClockMode::DONE, 100, 0, "100%"},
    };
    for (const Row& row : rows) {
        INFO(row.text);
        CHECK(print_card_text(face_of(row.mode, row.pct, row.left_s)) == row.text);
    }

    // The painter draws the text it is given.
    const PixelFormat format = GENERATE(PixelFormat::XRGB8888, PixelFormat::RGB565);
    CAPTURE(static_cast<int>(format));
    const auto hour = card_bytes(format, face_of(ClockMode::COUNTDOWN, 10, 3725));
    const auto minute = card_bytes(format, face_of(ClockMode::COUNTDOWN, 10, 59));
    const auto pct = card_bytes(format, face_of(ClockMode::PROGRESS, 10));
    CHECK(bytes_differing(hour, minute) > 0);
    CHECK(bytes_differing(minute, pct) > 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "a saver without its own display shows the card over its scene",
                 "[screensaver][screensaver_print_card]") {
    StarfieldScreensaver ss;
    ScreensaverStopOnExit<StarfieldScreensaver> stop_on_exit{ss};
    helix::ui::ClockInput reported;
    reported.print = {helix::ui::ClockPrintPhase::PRINTING, 3725, 34};
    ss.set_input_source([&reported] { return reported; });
    ss.start();
    REQUIRE(ss.is_active());
    advance_saver(ss, 33);
    REQUIRE(ss.print_card_shown());
    CHECK(ss.print_card_face().mode == ClockMode::COUNTDOWN);
    CHECK(print_card_text(ss.print_card_face()) == "1h02");

    // The card sits on screen, above the scene.
    lv_obj_t* card = ss.print_card_obj();
    REQUIRE(card != nullptr);
    lv_obj_update_layout(card);
    lv_area_t a;
    lv_obj_get_coords(card, &a);
    const lv_display_t* disp = lv_display_get_default();
    CHECK(a.x1 >= 0);
    CHECK(a.y1 >= 0);
    CHECK(a.x2 < lv_display_get_horizontal_resolution(disp));
    CHECK(a.y2 < lv_display_get_vertical_resolution(disp));
    CHECK(lv_obj_get_index(card) ==
          static_cast<int32_t>(lv_obj_get_child_count(lv_obj_get_parent(card))) - 1);

    // The setting hides a running print's card, never a paused or ended one.
    reported.show_print_progress = false;
    advance_saver(ss, 33);
    CHECK_FALSE(ss.print_card_shown());
    reported.print.phase = helix::ui::ClockPrintPhase::PAUSED;
    advance_saver(ss, 33);
    CHECK(ss.print_card_shown());
    reported.print.phase = helix::ui::ClockPrintPhase::FAILED;
    advance_saver(ss, 33);
    CHECK(ss.print_card_shown());
    CHECK(ss.print_card_face().mode == ClockMode::FAILED);
    reported.print.phase = helix::ui::ClockPrintPhase::NONE;
    advance_saver(ss, 33);
    CHECK_FALSE(ss.print_card_shown());

    // Stopping the saver takes the card with it; the next start makes a fresh one.
    reported.print.phase = helix::ui::ClockPrintPhase::PAUSED;
    advance_saver(ss, 33);
    REQUIRE(ss.print_card_shown());
    ss.stop();
    CHECK_FALSE(ss.print_card_shown());
    CHECK(ss.print_card_obj() == nullptr);
    ss.start();
    REQUIRE(ss.is_active());
    advance_saver(ss, 33);
    CHECK(ss.print_card_shown());
}

#endif // HELIX_ENABLE_SCREENSAVER
