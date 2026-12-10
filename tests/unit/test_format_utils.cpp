// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/scoped_tz.h"
#include "display_format.h"
#include "format_utils.h"
#include "lvgl.h"
#include "print_progress_text.h"

#include <cstring>
#include <ctime>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix::format;

// =============================================================================
// UNAVAILABLE constant
// =============================================================================

TEST_CASE("UNAVAILABLE constant is em dash", "[format_utils]") {
    CHECK(std::string(UNAVAILABLE) == "—");
}

// =============================================================================
// Percentage formatting
// =============================================================================

TEST_CASE("format_percent basic cases", "[format_utils][percent]") {
    char buf[16];

    SECTION("formats integer percentages") {
        CHECK(std::string(format_percent(0, buf, sizeof(buf))) == "0%");
        CHECK(std::string(format_percent(45, buf, sizeof(buf))) == "45%");
        CHECK(std::string(format_percent(100, buf, sizeof(buf))) == "100%");
    }

    SECTION("handles boundary values") {
        CHECK(std::string(format_percent(-5, buf, sizeof(buf))) == "-5%");
        CHECK(std::string(format_percent(255, buf, sizeof(buf))) == "255%");
    }
}

TEST_CASE("format_percent_float with decimals", "[format_utils][percent]") {
    char buf[16];

    SECTION("formats with 0 decimals") {
        CHECK(std::string(format_percent_float(45.7, 0, buf, sizeof(buf))) == "46%");
        CHECK(std::string(format_percent_float(100.0, 0, buf, sizeof(buf))) == "100%");
    }

    SECTION("formats with 1 decimal") {
        CHECK(std::string(format_percent_float(45.5, 1, buf, sizeof(buf))) == "45.5%");
        CHECK(std::string(format_percent_float(99.9, 1, buf, sizeof(buf))) == "99.9%");
    }

    SECTION("formats with 2 decimals") {
        CHECK(std::string(format_percent_float(45.55, 2, buf, sizeof(buf))) == "45.55%");
    }
}

// =============================================================================
// Distance formatting
// =============================================================================

TEST_CASE("format_distance_mm with precision", "[format_utils][distance]") {
    char buf[32];

    SECTION("formats with specified precision") {
        CHECK(std::string(format_distance_mm(1.234, 2, buf, sizeof(buf))) == "1.23 mm");
        CHECK(std::string(format_distance_mm(0.1, 3, buf, sizeof(buf))) == "0.100 mm");
        CHECK(std::string(format_distance_mm(10.0, 0, buf, sizeof(buf))) == "10 mm");
    }

    SECTION("handles negative values") {
        CHECK(std::string(format_distance_mm(-0.5, 2, buf, sizeof(buf))) == "-0.50 mm");
    }
}

// =============================================================================
// Speed formatting
// =============================================================================

TEST_CASE("format_speed_mm_s", "[format_utils][speed]") {
    char buf[32];

    CHECK(std::string(format_speed_mm_s(150.0, buf, sizeof(buf))) == "150 mm/s");
    CHECK(std::string(format_speed_mm_s(0.0, buf, sizeof(buf))) == "0 mm/s");
    CHECK(std::string(format_speed_mm_s(300.5, buf, sizeof(buf))) == "300 mm/s");
}

TEST_CASE("format_speed_mm_s_float", "[format_utils][speed]") {
    char buf[32];

    SECTION("Keeps the half steps square corner velocity is tuned in") {
        // format_speed_mm_s rounds 5.5 to "6 mm/s" (see the case above, where
        // 300.5 renders as "300"), which is why this variant exists.
        CHECK(std::string(format_speed_mm_s_float(5.5, 1, buf, sizeof(buf))) == "5.5 mm/s");
        CHECK(std::string(format_speed_mm_s_float(5.0, 1, buf, sizeof(buf))) == "5.0 mm/s");
        CHECK(std::string(format_speed_mm_s_float(20.0, 1, buf, sizeof(buf))) == "20.0 mm/s");
    }

    SECTION("Zero decimals matches the plain formatter") {
        CHECK(std::string(format_speed_mm_s_float(150.0, 0, buf, sizeof(buf))) == "150 mm/s");
    }

    SECTION("Two decimals") {
        CHECK(std::string(format_speed_mm_s_float(0.85, 2, buf, sizeof(buf))) == "0.85 mm/s");
    }

    SECTION("Negative decimal count is treated as zero rather than passed to printf") {
        CHECK(std::string(format_speed_mm_s_float(7.0, -1, buf, sizeof(buf))) == "7 mm/s");
    }
}

// =============================================================================
// Acceleration formatting
// =============================================================================

TEST_CASE("format_accel_mm_s2", "[format_utils][accel]") {
    char buf[32];

    CHECK(std::string(format_accel_mm_s2(3000.0, buf, sizeof(buf))) == "3000 mm/s²");
    CHECK(std::string(format_accel_mm_s2(500.0, buf, sizeof(buf))) == "500 mm/s²");
    CHECK(std::string(format_accel_mm_s2(0.0, buf, sizeof(buf))) == "0 mm/s²");
}

// =============================================================================
// Frequency formatting
// =============================================================================

TEST_CASE("format_frequency_hz", "[format_utils][frequency]") {
    char buf[32];

    CHECK(std::string(format_frequency_hz(48.5, buf, sizeof(buf))) == "48.5 Hz");
    CHECK(std::string(format_frequency_hz(60.0, buf, sizeof(buf))) == "60.0 Hz");
    CHECK(std::string(format_frequency_hz(0.0, buf, sizeof(buf))) == "0.0 Hz");
}

// =============================================================================
// Buffer safety
// =============================================================================

TEST_CASE("formatters handle small buffers safely", "[format_utils][safety]") {
    char tiny[4];

    SECTION("percent truncates safely") {
        format_percent(100, tiny, sizeof(tiny));
        CHECK(tiny[sizeof(tiny) - 1] == '\0');
    }

    SECTION("distance truncates safely") {
        format_distance_mm(123.456, 2, tiny, sizeof(tiny));
        CHECK(tiny[sizeof(tiny) - 1] == '\0');
    }
}

// =============================================================================
// Duration formatting (padded)
// =============================================================================

TEST_CASE("duration_padded shows seconds under 5 minutes", "[format_utils][duration]") {
    SECTION("zero seconds") {
        CHECK(duration_padded(0) == "0s");
    }

    SECTION("negative values") {
        CHECK(duration_padded(-10) == "0s");
    }

    SECTION("under 1 minute shows seconds only") {
        CHECK(duration_padded(5) == "5s");
        CHECK(duration_padded(30) == "30s");
        CHECK(duration_padded(59) == "59s");
    }

    SECTION("1 to 4 minutes shows minutes and seconds") {
        CHECK(duration_padded(60) == "1m 00s");
        CHECK(duration_padded(90) == "1m 30s");
        CHECK(duration_padded(150) == "2m 30s");
        CHECK(duration_padded(299) == "4m 59s");
    }

    SECTION("5 minutes and above shows minutes only") {
        CHECK(duration_padded(300) == "5m");
        CHECK(duration_padded(360) == "6m");
        CHECK(duration_padded(600) == "10m");
        CHECK(duration_padded(3540) == "59m");
    }

    SECTION("hours shows hours and padded minutes") {
        CHECK(duration_padded(3600) == "1h 00m");
        CHECK(duration_padded(3660) == "1h 01m");
        CHECK(duration_padded(7200) == "2h 00m");
        CHECK(duration_padded(7830) == "2h 10m");
    }
}

// =============================================================================
// Duration remaining formatting
// =============================================================================

TEST_CASE("duration_remaining shows seconds under 5 minutes", "[format_utils][duration]") {
    SECTION("zero seconds") {
        CHECK(duration_remaining(0) == "0 min left");
    }

    SECTION("negative values") {
        CHECK(duration_remaining(-10) == "0 min left");
    }

    SECTION("under 1 minute shows 0:SS") {
        CHECK(duration_remaining(5) == "0:05 left");
        CHECK(duration_remaining(30) == "0:30 left");
        CHECK(duration_remaining(59) == "0:59 left");
    }

    SECTION("1 to 4 minutes shows M:SS") {
        CHECK(duration_remaining(60) == "1:00 left");
        CHECK(duration_remaining(90) == "1:30 left");
        CHECK(duration_remaining(150) == "2:30 left");
        CHECK(duration_remaining(299) == "4:59 left");
    }

    SECTION("5 minutes and above shows minutes") {
        CHECK(duration_remaining(300) == "5 min left");
        CHECK(duration_remaining(360) == "6 min left");
        CHECK(duration_remaining(600) == "10 min left");
    }

    SECTION("hours shows H:MM") {
        CHECK(duration_remaining(3600) == "1:00 left");
        CHECK(duration_remaining(3660) == "1:01 left");
        CHECK(duration_remaining(7200) == "2:00 left");
    }
}

// =============================================================================
// Filament length formatting
// =============================================================================

TEST_CASE("format_filament_length formats correctly", "[format_utils][filament]") {
    SECTION("sub-meter values show as mm") {
        CHECK(format_filament_length(0) == "0mm");
        CHECK(format_filament_length(1) == "1mm");
        CHECK(format_filament_length(500) == "500mm");
        CHECK(format_filament_length(999) == "999mm");
    }

    SECTION("meter-range values show as meters with 1 decimal") {
        CHECK(format_filament_length(1000) == "1.0m");
        CHECK(format_filament_length(1500) == "1.5m");
        CHECK(format_filament_length(12500) == "12.5m");
        CHECK(format_filament_length(999999) == "1000.0m");
    }

    SECTION("kilometer-range values show as km with 2 decimals") {
        CHECK(format_filament_length(1000000) == "1.00km");
        CHECK(format_filament_length(1230000) == "1.23km");
    }
}

// =============================================================================
// Short date formatting (helix::ui)
// =============================================================================

TEST_CASE("format_short_date current year omits year", "[format_utils][date]") {
    // Build a timestamp for March 10 of the current year
    time_t now = time(nullptr);
    struct tm now_tm {};
    localtime_r(&now, &now_tm);

    struct tm target_tm {};
    target_tm.tm_year = now_tm.tm_year; // current year
    target_tm.tm_mon = 2;               // March (0-based)
    target_tm.tm_mday = 10;
    target_tm.tm_hour = 12;
    time_t ts = mktime(&target_tm);

    std::string result = helix::display_format::format_short_date(ts);
    // Should contain "Mar" and "10" but NOT a year suffix
    CHECK(result.find("Mar") != std::string::npos);
    CHECK(result.find("10") != std::string::npos);
    CHECK(result.find("'") == std::string::npos); // no year tick mark
}

TEST_CASE("format_short_date previous year includes year", "[format_utils][date]") {
    // Build a timestamp for June 15 of last year
    time_t now = time(nullptr);
    struct tm now_tm {};
    localtime_r(&now, &now_tm);

    struct tm target_tm {};
    target_tm.tm_year = now_tm.tm_year - 1; // previous year
    target_tm.tm_mon = 5;                   // June (0-based)
    target_tm.tm_mday = 15;
    target_tm.tm_hour = 12;
    time_t ts = mktime(&target_tm);

    std::string result = helix::display_format::format_short_date(ts);
    // Should contain "Jun", "15", and a year indicator
    CHECK(result.find("Jun") != std::string::npos);
    CHECK(result.find("15") != std::string::npos);
    CHECK(result.find("'") != std::string::npos); // year tick mark present
}

TEST_CASE("format_short_date handles zero timestamp", "[format_utils][date]") {
    // Unix epoch (1970-01-01) — always a different year, should show year
    std::string result = helix::display_format::format_short_date(0);
    CHECK(!result.empty());
    CHECK(result != "Unknown");
}

// =============================================================================
// ETA clock time formatting
// =============================================================================

// Helper: build a local time_t from hour:minute on 2026-03-27
static std::time_t make_ref_time(int hour, int minute) {
    struct tm t = {};
    t.tm_year = 126; // 2026
    t.tm_mon = 2;    // March
    t.tm_mday = 27;
    t.tm_hour = hour;
    t.tm_min = minute;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    return mktime(&t);
}

TEST_CASE("eta_clock_time produces clock time from remaining seconds", "[format_utils][eta]") {
    SECTION("30 minutes remaining from 14:00 gives 2:30 PM") {
        auto now = make_ref_time(14, 0);
        auto eta = eta_clock_time(30 * 60, now);
        CHECK(eta == "(~2:30 PM)");
    }

    SECTION("0 seconds remaining returns empty") {
        CHECK(eta_clock_time(0, make_ref_time(14, 0)).empty());
    }

    SECTION("negative remaining returns empty") {
        CHECK(eta_clock_time(-100, make_ref_time(14, 0)).empty());
    }

    SECTION("crosses midnight — 11 hours from 14:00 is 1:00 AM") {
        auto eta = eta_clock_time(11 * 3600, make_ref_time(14, 0));
        CHECK(eta == "(~1:00 AM)");
    }

    SECTION("very short remaining — 30 seconds from 23:59") {
        auto eta = eta_clock_time(30, make_ref_time(23, 59));
        CHECK(eta == "(~11:59 PM)");
    }

    SECTION("noon produces 12:00 PM") {
        auto eta = eta_clock_time(3600, make_ref_time(11, 0));
        CHECK(eta == "(~12:00 PM)");
    }

    SECTION("midnight produces 12:00 AM") {
        auto eta = eta_clock_time(3600, make_ref_time(23, 0));
        CHECK(eta == "(~12:00 AM)");
    }

    SECTION("48 hours remaining still produces valid output") {
        auto eta = eta_clock_time(48 * 3600, make_ref_time(10, 0));
        CHECK(!eta.empty());
        CHECK(eta.front() == '(');
        CHECK(eta.back() == ')');
    }
}

TEST_CASE("finish_clock counts the calendar days the finish falls after today",
          "[format_utils][eta]") {
    // Same day, then just past midnight, then two midnights later.
    auto same = finish_clock(3 * 3600, make_ref_time(14, 0), true);
    CHECK(same.time == "17:00");
    CHECK(same.days_later == 0);

    auto tomorrow = finish_clock(2 * 60, make_ref_time(23, 59), true);
    CHECK(tomorrow.time == "0:01");
    CHECK(tomorrow.days_later == 1);

    auto later = finish_clock(34 * 3600, make_ref_time(14, 0));
    CHECK(later.time == "12:00 AM");
    CHECK(later.days_later == 2);

    CHECK(finish_clock(0, make_ref_time(14, 0)).time.empty());
}

TEST_CASE("finish_clock reads the clock across a daylight-saving change", "[format_utils][eta]") {
    // New York springs forward at 2:00 on 2026-03-08: 36 hours after 14:00 on the
    // 7th is 03:00 on the 9th, not 02:00, and still two days later.
    helix::test::ScopedTz tz("America/New_York");
    struct tm t = {};
    t.tm_year = 126;
    t.tm_mon = 2;
    t.tm_mday = 7;
    t.tm_hour = 14;
    t.tm_isdst = -1;
    const std::time_t now = mktime(&t);

    auto across = finish_clock(36 * 3600, now, true);
    CHECK(across.time == "3:00");
    CHECK(across.days_later == 2);

    // 23:30 plus an hour lands at 00:30 on the change day: one day later.
    t.tm_hour = 23;
    t.tm_min = 30;
    auto midnight = finish_clock(3600, mktime(&t), true);
    CHECK(midnight.time == "0:30");
    CHECK(midnight.days_later == 1);
}

TEST_CASE("finish_text names the day only when the finish is a later one", "[format_utils][eta]") {
    CHECK(helix::ui::finish_text({"10:21 PM", 0}) == "Done 10:21 PM");
    CHECK(helix::ui::finish_text({"0:01", 1}) == "Done 0:01 +1");
    CHECK(helix::ui::finish_text({"", 0}).empty());
}

// =============================================================================
// Second-resolution time formatting (helix::ui)
// =============================================================================

TEST_CASE("format_time_with_seconds matches format_time plus seconds", "[format][time]") {
    struct tm t {};
    t.tm_hour = 14;
    t.tm_min = 32;
    t.tm_sec = 6;

    const std::string with_sec = helix::display_format::format_time_with_seconds(&t);
    const std::string without = helix::display_format::format_time(&t);

    // Same 12H/24H shape, one extra :SS field.
    CHECK(with_sec.find(":06") != std::string::npos);
    CHECK(with_sec.size() == without.size() + 3);
}

TEST_CASE("format_time_with_seconds zero-pads seconds", "[format][time]") {
    struct tm t {};
    t.tm_hour = 9;
    t.tm_min = 5;
    t.tm_sec = 3;
    CHECK(helix::display_format::format_time_with_seconds(&t).find(":03") != std::string::npos);
}

TEST_CASE("format_time_with_seconds is null-safe", "[format][time]") {
    // Matches format_time()'s null behavior, not empty() — see format_utils.h.
    CHECK(helix::display_format::format_time_with_seconds(nullptr) == helix::format::UNAVAILABLE);
}

TEST_CASE("eta_clock_time formats 24-hour clock when use_24h is true", "[format_utils][eta]") {
    SECTION("30 minutes remaining from 14:00 gives 14:30") {
        auto eta = eta_clock_time(30 * 60, make_ref_time(14, 0), true);
        CHECK(eta == "(~14:30)");
    }

    SECTION("crosses midnight — 11 hours from 14:00 is 1:00") {
        auto eta = eta_clock_time(11 * 3600, make_ref_time(14, 0), true);
        CHECK(eta == "(~1:00)");
    }

    SECTION("noon produces 12:00") {
        auto eta = eta_clock_time(3600, make_ref_time(11, 0), true);
        CHECK(eta == "(~12:00)");
    }

    SECTION("midnight produces 0:00") {
        auto eta = eta_clock_time(3600, make_ref_time(23, 0), true);
        CHECK(eta == "(~0:00)");
    }

    SECTION("morning time 9:15") {
        auto eta = eta_clock_time(15 * 60, make_ref_time(9, 0), true);
        CHECK(eta == "(~9:15)");
    }
}

namespace {

/// Stands in for lv_translation_get(): tags each unit format so a test can see
/// that every duration formatter looked its format up.
const char* bracket_units(const char* format) {
    static const std::pair<const char*, const char*> kTable[] = {
        {"%ds", "[%d s]"},
        {"%dm", "[%d m]"},
        {"%dh", "[%d h]"},
        {"%dh %dm", "[%d h %d m]"},
        {"%dm %02ds", "[%d m %02d s]"},
        {"%dh %02dm", "[%d h %02d m]"},
        {"%d min", "[%d min]"},
        {"%d:%02d left", "[%d:%02d left]"},
        {"%d min left", "[%d min left]"},
    };
    for (const auto& [from, to] : kTable) {
        if (std::strcmp(from, format) == 0) {
            return to;
        }
    }
    return format;
}

struct TranslatorGuard {
    explicit TranslatorGuard(Translator translator) {
        set_translator(translator);
    }
    ~TranslatorGuard() {
        set_translator(nullptr);
    }
};

} // namespace

TEST_CASE("Every duration formatter looks its unit format up", "[format_utils][duration][i18n]") {
    TranslatorGuard guard(bracket_units);

    CHECK(duration(0) == "[0 s]");
    CHECK(duration(45) == "[45 s]");
    CHECK(duration(600) == "[10 m]");
    CHECK(duration(7200) == "[2 h]");
    CHECK(duration(3900) == "[1 h 5 m]");

    char buf[64];
    CHECK(duration_to_buffer(buf, sizeof(buf), 3900) == std::strlen("[1 h 5 m]"));
    CHECK(std::string(buf) == "[1 h 5 m]");

    CHECK(duration_from_minutes(0) == "[0 min]");
    CHECK(duration_from_minutes(5) == "[5 min]");
    CHECK(duration_from_minutes(120) == "[2 h]");
    CHECK(duration_from_minutes(65) == "[1 h 5 m]");

    CHECK(duration_remaining(0) == "[0 min left]");
    CHECK(duration_remaining(125) == "[2:05 left]");
    CHECK(duration_remaining(45) == "[0:45 left]");
    CHECK(duration_remaining(600) == "[10 min left]");
    CHECK(duration_remaining(3900) == "[1:05 left]");

    CHECK(duration_padded(0) == "[0 s]");
    CHECK(duration_padded(125) == "[2 m 05 s]");
    CHECK(duration_padded(600) == "[10 m]");
    CHECK(duration_padded(3900) == "[1 h 05 m]");
}

TEST_CASE("parse_http_date reads an IMF-fixdate as UTC", "[format_utils][http_date]") {
    std::time_t t = 0;
    REQUIRE(helix::format::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT", t));
    CHECK(t == 784111777);
    REQUIRE(helix::format::parse_http_date("Mon, 05 Oct 2026 05:30:40 GMT", t));
    CHECK(t == 1791178240);
    // Leap day, and the first second of a year (January is the March-based year's tail).
    REQUIRE(helix::format::parse_http_date("Thu, 29 Feb 2024 00:00:00 GMT", t));
    CHECK(t == 1709164800);
    REQUIRE(helix::format::parse_http_date("Thu, 01 Jan 1970 00:00:00 GMT", t));
    CHECK(t == 0);
}

TEST_CASE("parse_http_date rejects what is not an IMF-fixdate", "[format_utils][http_date]") {
    std::time_t t = 42;
    CHECK_FALSE(helix::format::parse_http_date(nullptr, t));
    CHECK_FALSE(helix::format::parse_http_date("", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 08:49:37 PST", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Foo 1994 08:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 25:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sunday, 06-Nov-94 08:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMTX", t));
    CHECK_FALSE(helix::format::parse_http_date("Tue, 31 Feb 2026 00:00:00 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Thu, 29 Feb 2026 00:00:00 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Thu, 31 Apr 2026 00:00:00 GMT", t));
    CHECK(t == 42);
}

TEST_CASE("Object height reads as unavailable when unknown", "[ui][metadata][qidi_3mf]") {
    using helix::display_format::format_print_height;
    CHECK(format_print_height(42.0) == "42 mm");
    CHECK(format_print_height(4.5) == "4.5 mm");
    CHECK(format_print_height(0.0) == helix::format::UNAVAILABLE);
}

TEST_CASE("Layer height reads as unavailable when unknown", "[ui][metadata][qidi_3mf]") {
    using helix::display_format::format_layer_height;
    CHECK(format_layer_height(0.2) == "0.20 mm");
    CHECK(format_layer_height(0.0) == helix::format::UNAVAILABLE);
}

TEST_CASE("Layer stack shows what is known of the count and the height",
          "[ui][metadata][layer_stack]") {
    using helix::display_format::format_layer_stack;
    const struct {
        uint32_t count;
        double height;
        const char* want;
    } cases[] = {
        {240, 0.2, "240 × 0.20 mm"},
        {1, 0.12, "1 × 0.12 mm"},
        {240, 0.0, "240 layers"},
        {1, 0.0, "1 layer"},
        {0, 0.28, "0.28 mm"},
        {0, -1.0, helix::format::UNAVAILABLE},
        {0, 0.0, helix::format::UNAVAILABLE},
    };
    for (const auto& c : cases) {
        INFO(c.count << " / " << c.height);
        CHECK(format_layer_stack(c.count, c.height) == c.want);
    }
}

TEST_CASE("parse_http_date keeps scanf's field widths and spacing", "[format_utils][http_date]") {
    std::time_t t = 42;
    // Single-digit day and extra blanks between fields still read.
    REQUIRE(helix::format::parse_http_date("Sun,  6 Nov 1994  08:49:37   GMT", t));
    CHECK(t == 784111777);
    // Day-name letters are free text; any run of letters is accepted.
    REQUIRE(helix::format::parse_http_date("Xyzzy, 06 Nov 1994 08:49:37 GMT", t));
    CHECK(t == 784111777);

    t = 42;
    CHECK_FALSE(helix::format::parse_http_date(", 06 Nov 1994 08:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun 06 Nov 1994 08:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 08:49 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 08:49:37", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 08:49:37 GMT ", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, aa Nov 1994 08:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1969 08:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 19944 08:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 08:60:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 06 Nov 1994 -8:49:37 GMT", t));
    CHECK_FALSE(helix::format::parse_http_date("Sun, 99999999999 Nov 1994 08:49:37 GMT", t));
    CHECK(t == 42);
}
