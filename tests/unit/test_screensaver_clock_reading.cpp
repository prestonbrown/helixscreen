// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/screensaver_clock_scopes.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "display_settings_manager.h"
#include "locale_formats.h"
#include "screensaver_clock.h"
#include "screensaver_clock_reading.h"
#include "screensaver_stroke_digits.h"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::TimeFormat;
using helix::ui::clock_time;
using helix::ui::ClockDate;
using helix::ui::ClockMeridiem;
using helix::ui::ClockMode;
using helix::ui::ClockTime;
using helix::ui::StrokeDigitSet;

using helix::test::hms;
using helix::test::LanguageScope;
using helix::test::TestFrame;
using helix::test::TimeFormatScope;

// Time and readings

TEST_CASE("clock_time shows 12-hour and 24-hour time with seconds and the marker",
          "[screensaver][clock_reading]") {
    const ClockTime evening = clock_time(hms(21, 28, 7), false);
    CHECK(evening.hour == 9);
    CHECK(evening.hour_of_day == 21);
    CHECK(evening.minute == 28);
    CHECK(evening.second == 7);
    CHECK(evening.meridiem == ClockMeridiem::PM);

    const ClockTime midnight = clock_time(0, false);
    CHECK(midnight.hour == 12);
    CHECK(midnight.meridiem == ClockMeridiem::AM);

    const ClockTime noon = clock_time(hms(12, 0), false);
    CHECK(noon.hour == 12);
    CHECK(noon.meridiem == ClockMeridiem::PM);

    const ClockTime morning = clock_time(hms(9, 0), true);
    CHECK(morning.hour == 9);
    CHECK(morning.meridiem == ClockMeridiem::NONE);

    const ClockTime wrapped = clock_time(-1, true);
    CHECK(wrapped.hour == 23);
    CHECK(wrapped.minute == 59);
    CHECK(wrapped.second == 59);
}

// Stroke digits

TEST_CASE("a stroke digit's centre line is fully covered", "[screensaver][clock_reading]") {
    StrokeDigitSet thin;
    helix::ui::build_stroke_digits(50, 0.06f, thin);
    // Digit one's upright runs at x = 0.55 path units, shifted by half a stroke into the box.
    const auto x = static_cast<int32_t>((0.55f + 0.03f) * 50.0f);
    CHECK(thin.at(1, x, thin.h / 2) >= 250);
    CHECK(thin.at(1, 2, thin.h / 2) == 0);
}

TEST_CASE("a stroke digit hanging off the frame writes only inside it",
          "[screensaver][clock_reading]") {
    StrokeDigitSet set;
    helix::ui::build_stroke_digits(20, 0.2f, set);
    const helix::ui::Rgb white{255, 255, 255};
    TestFrame frame(static_cast<uint32_t>(set.w), static_cast<uint32_t>(set.h),
                    helix::ui::PixelFormat::XRGB8888);
    helix::ui::PixelWriter writer(frame.target);
    helix::ui::blit_stroke_digit(writer, set, 8, -set.w / 2, -set.h / 2, white, 1.0f);
    helix::ui::blit_stroke_digit(writer, set, 8, set.w / 2, set.h / 2, white, 1.0f);
    CHECK(frame.padding_intact());
    CHECK(std::any_of(frame.bytes.begin(), frame.bytes.end(), [](uint8_t b) { return b == 255; }));
}

// Text

namespace {

/// The weekday in the active language. With the system locale active the name
/// is whatever this host's libc spells (macOS capitalises French, glibc does
/// not), so the expectation is libc's own; with the built-in tables it is the
/// pinned spelling.
std::string expected_weekday(const struct tm& day, const char* table_name) {
    if (!helix::locale::locale_uses_system_locale())
        return table_name;
    char buf[64];
    strftime(buf, sizeof(buf), "%A", &day);
    return buf;
}

struct tm october_21_2019() {
    struct tm t {};
    t.tm_year = 2019 - 1900;
    t.tm_mon = 9;
    t.tm_mday = 21;
    t.tm_wday = 1;
    return t;
}

} // namespace

// [slow]: loads a translation pack per language.
TEST_CASE_METHOD(LVGLTestFixture, "the long date and weekday read in the active language",
                 "[screensaver][clock_reading][locale][slow]") {
    const struct tm day = october_21_2019();
    {
        LanguageScope lang("en");
        CHECK(helix::locale::format_localized_long_date(&day) == "October 21, 2019");
        CHECK(helix::locale::format_localized_weekday(&day) == "Monday");
    }
    {
        LanguageScope lang("de");
        CHECK(helix::locale::format_localized_long_date(&day) == "21. Oktober 2019");
        CHECK(helix::locale::format_localized_weekday(&day) == expected_weekday(day, "Montag"));
    }
    {
        LanguageScope lang("fr");
        CHECK(helix::locale::format_localized_long_date(&day) == "21 octobre 2019");
        CHECK(helix::locale::format_localized_weekday(&day) == expected_weekday(day, "lundi"));
    }
    {
        LanguageScope lang("es");
        CHECK(helix::locale::format_localized_long_date(&day) == "21 de octubre de 2019");
        CHECK(helix::locale::format_localized_weekday(&day) == expected_weekday(day, "lunes"));
    }
    {
        LanguageScope lang("ja");
        CHECK(helix::locale::format_localized_long_date(&day) == "2019年10月21日");
        CHECK(helix::locale::format_localized_weekday(&day) == expected_weekday(day, "月曜日"));
    }
    {
        LanguageScope lang("ko");
        CHECK(helix::locale::format_localized_long_date(&day) == "2019년 10월 21일");
        CHECK(helix::locale::format_localized_weekday(&day) == expected_weekday(day, "월요일"));
    }
    {
        LanguageScope lang("ru");
        CHECK(helix::locale::format_localized_long_date(&day) == "21 октября 2019");
    }
    {
        LanguageScope lang("xx");
        CHECK(helix::locale::format_localized_long_date(&day) == "October 21, 2019");
    }
    CHECK(helix::locale::format_localized_weekday(nullptr).empty());
}

TEST_CASE_METHOD(LVGLTestFixture, "each clock mode reads its words, with the date and meridiem",
                 "[screensaver][clock_reading]") {
    LanguageScope lang("en");
    TimeFormatScope format(TimeFormat::HOUR_12);
    struct Row {
        ClockMode mode;
        bool has_countdown;
        std::string word;   // the state word, when the clock spells words
        std::string symbol; // and when it draws a symbol instead
        std::string eta;
        std::string left;
    };
    const std::string pause(1, helix::ui::kGlyphPause);
    const std::string check(1, helix::ui::kGlyphCheck);
    const std::string cross(1, helix::ui::kGlyphCross);
    const std::string square(1, helix::ui::kGlyphSquare);
    const Row rows[] = {
        {ClockMode::CLOCK, false, "", "", "", ""},
        {ClockMode::PROGRESS, false, "", "", "37%", ""},
        {ClockMode::COUNTDOWN, false, "", "", "ETA 10:40 PM", "1h 12m left"},
        {ClockMode::PAUSED, true, "PAUSE", pause, "PAUSED", "1h 12m left"},
        {ClockMode::PAUSED, false, "PAUSE", pause, "PAUSED", ""},
        {ClockMode::DONE, false, "DONE", check, "DONE", ""},
        {ClockMode::FAILED, false, "FAIL", cross, "FAILED", ""},
        {ClockMode::CANCELLED, false, "STOP", square, "CANCELED", ""},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.mode), row.has_countdown);
        helix::ui::ClockReading reading;
        reading.mode = row.mode;
        reading.has_countdown = row.has_countdown;
        reading.eta_minute_of_day = 1360;
        reading.countdown_s = 4320;
        reading.progress_pct = 37;
        CHECK(std::string(helix::ui::clock_state_word(row.mode, true)) == row.word);
        CHECK(std::string(helix::ui::clock_state_word(row.mode, false)) == row.symbol);
        const helix::ui::ClockPrintText text = helix::ui::clock_print_text(reading);
        CHECK(text.eta == row.eta);
        CHECK(text.left == row.left);
    }
    const helix::ui::ClockDateText date = helix::ui::clock_date_text(ClockDate{2019, 10, 21, 1});
    CHECK(date.date == "October 21, 2019");
    CHECK(date.weekday == "Monday");
    CHECK(helix::ui::clock_meridiem_text(ClockMeridiem::AM) == "AM");
    CHECK(helix::ui::clock_meridiem_text(ClockMeridiem::PM) == "PM");
    CHECK(helix::ui::clock_meridiem_text(ClockMeridiem::NONE).empty());
}

#endif // HELIX_ENABLE_SCREENSAVER
