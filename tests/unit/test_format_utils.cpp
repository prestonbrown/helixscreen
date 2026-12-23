// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/scoped_tz.h"
#include "display_format.h"
#include "format_utils.h"
#include "locale_formats.h"
#include "lvgl.h"
#include "print_progress_text.h"
#include "utils/decimal_parse.h"

#include <clocale>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix::format;

TEST_CASE("unit formatters print value and unit", "[format_utils]") {
    char buf[32];
    CHECK(std::string(UNAVAILABLE) == "—");
    const auto is = [](const char* got, const char* want) { CHECK(std::string(got) == want); };
    const size_t n = sizeof(buf);

    is(format_percent(45, buf, n), "45%");
    is(format_percent(-5, buf, n), "-5%");
    is(format_percent(255, buf, n), "255%");
    is(format_percent_float(45.7, 0, buf, n), "46%");
    is(format_percent_float(45.55, 2, buf, n), "45.55%");
    is(format_distance_mm(1.234, 2, buf, n), "1.23 mm");
    is(format_distance_mm(10.0, 0, buf, n), "10 mm");
    is(format_distance_mm(-0.5, 2, buf, n), "-0.50 mm");
    is(format_speed_mm_s(150.0, buf, n), "150 mm/s");
    is(format_speed_mm_s(300.5, buf, n), "300 mm/s");
    // Keeps the half steps square corner velocity is tuned in.
    is(format_speed_mm_s_float(5.5, 1, buf, n), "5.5 mm/s");
    is(format_speed_mm_s_float(7.0, -1, buf, n), "7 mm/s");
    is(format_accel_mm_s2(3000.0, buf, n), "3000 mm/s²");
    is(format_frequency_hz(48.5, buf, n), "48.5 Hz");

    char tiny[4];
    format_distance_mm(123.456, 2, tiny, sizeof(tiny));
    CHECK(tiny[sizeof(tiny) - 1] == '\0');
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

TEST_CASE("duration formatters pick their shape by length and translate it",
          "[format_utils][duration][i18n]") {
    struct Row {
        const char* name;
        std::string (*format)(int);
        int value;
        const char* english;
        const char* translated;
    };
    const auto plain = [](int s) { return std::string(duration(s)); };
    const auto padded = [](int s) { return std::string(duration_padded(s)); };
    const auto remaining = [](int s) { return std::string(duration_remaining(s)); };
    const auto minutes = [](int m) { return std::string(duration_from_minutes(m)); };
    const Row rows[] = {
        {"duration", plain, 0, "0s", "[0 s]"},
        {"duration", plain, 45, "45s", "[45 s]"},
        {"duration", plain, 600, "10m", "[10 m]"},
        {"duration", plain, 7200, "2h", "[2 h]"},
        {"duration", plain, 3900, "1h 5m", "[1 h 5 m]"},
        {"from minutes", minutes, 0, "0 min", "[0 min]"},
        {"from minutes", minutes, 5, "5 min", "[5 min]"},
        {"from minutes", minutes, 120, "2h", "[2 h]"},
        {"from minutes", minutes, 65, "1h 5m", "[1 h 5 m]"},
        {"padded", padded, -10, "0s", "[0 s]"},
        {"padded", padded, 59, "59s", "[59 s]"},
        {"padded", padded, 60, "1m 00s", "[1 m 00 s]"},
        {"padded", padded, 299, "4m 59s", "[4 m 59 s]"},
        {"padded", padded, 300, "5m", "[5 m]"},
        {"padded", padded, 3540, "59m", "[59 m]"},
        {"padded", padded, 3600, "1h 00m", "[1 h 00 m]"},
        {"padded", padded, 7830, "2h 10m", "[2 h 10 m]"},
        {"remaining", remaining, -10, "0 min left", "[0 min left]"},
        {"remaining", remaining, 5, "0:05 left", "[0:05 left]"},
        {"remaining", remaining, 59, "0:59 left", "[0:59 left]"},
        {"remaining", remaining, 60, "1:00 left", "[1:00 left]"},
        {"remaining", remaining, 299, "4:59 left", "[4:59 left]"},
        {"remaining", remaining, 300, "5 min left", "[5 min left]"},
        {"remaining", remaining, 600, "10 min left", "[10 min left]"},
        {"remaining", remaining, 3600, "1:00 left", "[1:00 left]"},
        {"remaining", remaining, 3660, "1:01 left", "[1:01 left]"},
    };
    for (const Row& row : rows) {
        INFO(row.name << " " << row.value);
        CHECK(row.format(row.value) == row.english);
        TranslatorGuard guard(bracket_units);
        CHECK(row.format(row.value) == row.translated);
    }

    TranslatorGuard guard(bracket_units);
    char buf[64];
    CHECK(duration_to_buffer(buf, sizeof(buf), 3900) == std::strlen("[1 h 5 m]"));
    CHECK(std::string(buf) == "[1 h 5 m]");
}

TEST_CASE("format_short_date names the year only when it is not this one", "[format_utils][date]") {
    const auto noon = [](int years_ago, int month, int day) {
        const time_t now = time(nullptr);
        struct tm t {};
        localtime_r(&now, &t);
        struct tm target {};
        target.tm_year = t.tm_year - years_ago;
        target.tm_mon = month;
        target.tm_mday = day;
        target.tm_hour = 12;
        return helix::display_format::format_short_date(mktime(&target));
    };
    const std::string this_year = noon(0, 2, 10);
    CHECK(this_year.find("Mar") != std::string::npos);
    CHECK(this_year.find("10") != std::string::npos);
    CHECK(this_year.find("'") == std::string::npos);

    const std::string last_year = noon(1, 5, 15);
    CHECK(last_year.find("Jun") != std::string::npos);
    CHECK(last_year.find("15") != std::string::npos);
    CHECK(last_year.find("'") != std::string::npos);

    const std::string epoch = helix::display_format::format_short_date(0);
    CHECK_FALSE(epoch.empty());
    CHECK(epoch != "Unknown");
}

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

TEST_CASE("finish_clock writes the 12-hour marker in the active language", "[format_utils][eta]") {
    helix::locale::locale_set_language("ko");
    const auto pm = finish_clock(3 * 3600, make_ref_time(14, 0));
    const auto am = finish_clock(34 * 3600, make_ref_time(14, 0));
    helix::locale::locale_set_language("en");
    CHECK(pm.time == "오후 5:00");
    CHECK(am.time == "오전 12:00");
}

TEST_CASE("finish_text names the day only when the finish is a later one", "[format_utils][eta]") {
    CHECK(helix::ui::finish_text({"10:21 PM", 0}) == "Done 10:21 PM");
    CHECK(helix::ui::finish_text({"0:01", 1}) == "Done 0:01 +1");
    CHECK(helix::ui::finish_text({"", 0}).empty());
}

TEST_CASE("parse_http_date reads an IMF-fixdate as UTC and nothing else",
          "[format_utils][http_date]") {
    const struct {
        const char* text;
        std::time_t want;
    } good[] = {
        {"Sun, 06 Nov 1994 08:49:37 GMT", 784111777},
        {"Mon, 05 Oct 2026 05:30:40 GMT", 1791178240},
        {"Thu, 29 Feb 2024 00:00:00 GMT", 1709164800},
        {"Thu, 01 Jan 1970 00:00:00 GMT", 0},
        // scanf's widths and spacing: one-digit day, extra blanks, any day-name letters.
        {"Sun,  6 Nov 1994  08:49:37   GMT", 784111777},
        {"Xyzzy, 06 Nov 1994 08:49:37 GMT", 784111777},
    };
    for (const auto& row : good) {
        INFO(row.text);
        std::time_t t = 42;
        REQUIRE(helix::format::parse_http_date(row.text, t));
        CHECK(t == row.want);
    }
    const char* bad[] = {
        nullptr,
        "",
        "Sun, 06 Nov 1994 08:49:37 PST",
        "Sun, 06 Foo 1994 08:49:37 GMT",
        "Sun, 06 Nov 1994 25:49:37 GMT",
        "Sun, 06 Nov 1994 08:60:37 GMT",
        "Sun, 06 Nov 1994 -8:49:37 GMT",
        "Sunday, 06-Nov-94 08:49:37 GMT",
        "Sun, 06 Nov 1994 08:49:37 GMTX",
        "Sun, 06 Nov 1994 08:49:37 GMT ",
        "Sun, 06 Nov 1994 08:49:37",
        "Sun, 06 Nov 1994 08:49 GMT",
        "Tue, 31 Feb 2026 00:00:00 GMT",
        "Thu, 29 Feb 2026 00:00:00 GMT",
        "Thu, 31 Apr 2026 00:00:00 GMT",
        ", 06 Nov 1994 08:49:37 GMT",
        "Sun 06 Nov 1994 08:49:37 GMT",
        "Sun, aa Nov 1994 08:49:37 GMT",
        "Sun, 06 Nov 1969 08:49:37 GMT",
        "Sun, 06 Nov 19944 08:49:37 GMT",
        "Sun, 99999999999 Nov 1994 08:49:37 GMT",
    };
    for (const char* text : bad) {
        INFO((text ? text : "(null)"));
        std::time_t t = 42;
        CHECK_FALSE(helix::format::parse_http_date(text, t));
        CHECK(t == 42);
    }
}

TEST_CASE("heights and the layer stack show only what is known",
          "[ui][metadata][layer_stack][qidi_3mf]") {
    using helix::display_format::format_layer_height;
    using helix::display_format::format_layer_stack;
    using helix::display_format::format_print_height;
    CHECK(format_print_height(42.0) == "42 mm");
    CHECK(format_print_height(4.5) == "4.5 mm");
    CHECK(format_print_height(0.0) == helix::format::UNAVAILABLE);
    CHECK(format_layer_height(0.2) == "0.20 mm");
    CHECK(format_layer_height(0.0) == helix::format::UNAVAILABLE);

    const struct {
        uint32_t count;
        double height;
        const char* want;
    } rows[] = {
        {240, 0.2, "240 × 0.20 mm"},
        {1, 0.12, "1 × 0.12 mm"},
        {240, 0.0, "240 layers"},
        {1, 0.0, "1 layer"},
        {0, 0.28, "0.28 mm"},
        {0, -1.0, helix::format::UNAVAILABLE},
        {0, 0.0, helix::format::UNAVAILABLE},
    };
    for (const auto& row : rows) {
        INFO(row.count << " / " << row.height);
        CHECK(format_layer_stack(row.count, row.height) == row.want);
    }
}

using Catch::Approx;
using helix::parse_decimal;

namespace {

float parse(const std::string& s) {
    float value = -1.0f;
    const auto [ptr, ec] = parse_decimal(s.data(), s.data() + s.size(), value);
    REQUIRE(ec == std::errc{});
    REQUIRE(ptr == s.data() + s.size());
    return value;
}

} // namespace

TEST_CASE("parse_decimal - decimal point is always '.' regardless of the process locale",
          "[decimal_parse]") {
    std::string saved = std::setlocale(LC_NUMERIC, nullptr);
    const char* applied = std::setlocale(LC_NUMERIC, "de_DE.UTF-8");
    if (applied == nullptr) {
        WARN("de_DE.UTF-8 locale not installed; checking the unchanged process locale only");
    }
    // A comma-decimal locale would read "42,5" as 42.5 and stop "42.5" at the dot.
    CHECK(parse("42.5") == Approx(42.5f));
    std::string comma = "42,5";
    float value = 0.0f;
    const auto [ptr, ec] = parse_decimal(comma.data(), comma.data() + comma.size(), value);
    CHECK(ec == std::errc{});
    CHECK(ptr == comma.data() + 2); // the comma is never a decimal separator
    CHECK(value == Approx(42.0f));
    std::setlocale(LC_NUMERIC, saved.c_str());
}

using helix::display_format::format_layer_progress_compact;
using helix::display_format::format_layer_z;

// The strings stay translation-neutral: their width is the row's budget.
TEST_CASE_METHOD(HelixTestFixture, "compact layer progress shows count, known total and Z",
                 "[format][layer]") {
    const struct {
        int layer, total;
        bool exact;
        int z_centimm;
        const char* want;
    } rows[] = {
        {42, 213, true, 0, "42 / 213"},
        // No layer count from the slicer: "7 / 0" would be worse than no total.
        {7, 0, true, 0, "7"},
        {7, -1, true, 0, "7"},
        {42, 213, false, 0, "~42 / 213"},
        {7, 0, false, 0, "~7"},
        {474, 1334, true, 5540, "474 / 1334 · 55.4mm"},
        {42, 213, false, 2450, "~42 / 213 · 24.5mm"},
        {7, 0, true, 1005, "7 · 10.1mm"},
        {42, 213, true, -5, "42 / 213"},
    };
    for (const auto& row : rows) {
        INFO(row.want);
        CHECK(format_layer_progress_compact(row.layer, row.total, row.exact, row.z_centimm) ==
              row.want);
    }
    CHECK(format_layer_z(2400) == "· 24.0mm");
    CHECK(format_layer_z(1005) == "· 10.1mm");
    CHECK(format_layer_z(0).empty());
    CHECK(format_layer_z(-5).empty());
}
