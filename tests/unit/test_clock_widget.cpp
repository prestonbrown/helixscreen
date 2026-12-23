// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "display_format.h"
#include "format_utils.h"
#include "locale_formats.h"
#include "panel_widget_manager.h"
#include "src/ui/panel_widgets/clock_model.h"
#include "src/ui/panel_widgets/clock_widget.h"
#include "system_settings_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

class ClockWidgetFixture : public LVGLTestFixture {
  public:
    ClockWidgetFixture() {
        // Idempotent — safe to call per test case, no static guard needed
        PanelWidgetManager::instance().init_widget_subjects();
    }

    /// Create a minimal mock widget tree (no XML required)
    lv_obj_t* create_mock_clock(lv_obj_t* parent) {
        lv_obj_t* container = lv_obj_create(parent);
        lv_obj_set_name(container, "panel_widget_clock");

        lv_obj_t* time_label = lv_obj_create(container);
        lv_obj_set_name(time_label, "clock_time");

        lv_obj_t* date_label = lv_obj_create(container);
        lv_obj_set_name(date_label, "clock_date");

        lv_obj_t* uptime_label = lv_obj_create(container);
        lv_obj_set_name(uptime_label, "clock_uptime");

        return container;
    }
};

TEST_CASE_METHOD(ClockWidgetFixture, "ClockWidget: detach stops the time ticking",
                 "[clock_widget]") {
    ClockWidget widget("clock");
    widget.attach_tile(create_mock_clock(test_screen()), test_screen());
    widget.on_activate();
    REQUIRE(clock_model_ticking());

    // Detach stops the tick even if on_deactivate() wasn't called
    widget.detach_tile();
    CHECK_FALSE(clock_model_ticking());
}

TEST_CASE_METHOD(ClockWidgetFixture,
                 "ClockWidget: one clock leaving the screen keeps another one's time ticking",
                 "[clock_widget][multi_instance]") {
    ClockWidget first("clock");
    ClockWidget second("clock:2");
    first.attach_tile(create_mock_clock(test_screen()), test_screen());
    second.attach_tile(create_mock_clock(test_screen()), test_screen());
    first.on_activate();
    second.on_activate();

    second.on_deactivate();
    CHECK(clock_model_ticking());

    first.on_deactivate();
    CHECK_FALSE(clock_model_ticking());

    first.detach_tile();
    second.detach_tile();
}

TEST_CASE_METHOD(ClockWidgetFixture, "ClockWidget: subjects populated on attach",
                 "[clock_widget]") {
    ClockWidget widget("clock");
    lv_obj_t* container = create_mock_clock(test_screen());

    // attach() refreshes the shared texts immediately
    widget.attach_tile(container, test_screen());

    auto* time_subj = lv_xml_get_subject(nullptr, "clock_time_text");
    auto* date_subj = lv_xml_get_subject(nullptr, "clock_date_text");
    auto* uptime_subj = lv_xml_get_subject(nullptr, "clock_uptime_text");

    REQUIRE(time_subj != nullptr);
    REQUIRE(date_subj != nullptr);
    REQUIRE(uptime_subj != nullptr);

    // Time should be populated (not placeholder)
    REQUIRE(std::string(lv_subject_get_string(time_subj)) != "--:--");

    // Date should be populated (not empty)
    REQUIRE(std::string(lv_subject_get_string(date_subj)).size() > 0);

    // Uptime should be populated (starts with "Up: ")
    std::string uptime = lv_subject_get_string(uptime_subj);
    REQUIRE(uptime.find("Up: ") == 0);

    widget.detach_tile();
}

// Locale-aware date formatting tests

// [slow]: loads a translation pack per language.
TEST_CASE_METHOD(HelixTestFixture, "Locale date, long date, month-day and modified date",
                 "[clock_widget][i18n][slow]") {
    struct Row {
        const char* lang;
        const char* date;      // part of the short date
        const char* month_day; // how the month-day starts; nullptr: not asserted
        const char* long_date; // nullptr: not asserted
    };
    const Row rows[] = {
        {"en", "Fri, Feb 28", "Feb 28", nullptr},
        {"en-GB", "Fri, 28 Feb", nullptr, nullptr},
        {"de", "28.", "28. ", nullptr},
        {"fr", ", 28 ", "28 ", nullptr},
        {"es", ", 28 ", nullptr, nullptr},
        {"pt", ", 28 ", nullptr, nullptr},
        {"it", ", 28 ", nullptr, nullptr},
        {"ru", ", 28 ", nullptr, nullptr},
        {"ja", "2/28", "2/28", nullptr},
        {"zh", "2/28", nullptr, nullptr},
        // A regional code dates like its base language.
        {"de-AT", "28.", nullptr, "28. Februar 2026"},
        {"pt-BR", ", 28 ", nullptr, "28 de fevereiro de 2026"},
        {"ja-JP", "2/28", nullptr, "2026年2月28日"},
        {"xx", "Fri, Feb 28", nullptr, nullptr},
    };
    // February 28, 2026 14:30, with tm_wday saying Friday: day names follow tm_wday.
    struct tm test_tm = {};
    test_tm.tm_year = 126;
    test_tm.tm_mon = 1;
    test_tm.tm_mday = 28;
    test_tm.tm_hour = 14;
    test_tm.tm_min = 30;
    test_tm.tm_wday = 5;

    using namespace helix::locale;
    auto set = [](const char* lang) {
        helix::SystemSettingsManager::instance().set_language(lang);
        locale_set_language(lang);
    };
    for (const auto& row : rows) {
        CAPTURE(row.lang);
        set(row.lang);
        const std::string date = format_localized_date(&test_tm);
        CHECK(date.find(row.date) != std::string::npos);
        const std::string month_day = format_localized_month_day(&test_tm);
        const std::string time = helix::display_format::format_time(&test_tm);
        CHECK(month_day.find(time) == std::string::npos);
        CHECK(format_localized_modified_date(&test_tm) == month_day + " " + time);
        if (row.month_day) {
            CHECK(month_day.rfind(row.month_day, 0) == 0);
        }
        if (row.long_date) {
            CHECK(format_localized_long_date(&test_tm) == row.long_date);
        }
    }

    // A single-digit month takes no padding.
    set("ja");
    test_tm.tm_mon = 0;
    test_tm.tm_mday = 5;
    CHECK(format_localized_date(&test_tm).find("1/5") != std::string::npos);

    CHECK(format_localized_date(nullptr) == helix::format::UNAVAILABLE);
    CHECK(format_localized_month_day(nullptr) == helix::format::UNAVAILABLE);
    CHECK(format_localized_modified_date(nullptr) == helix::format::UNAVAILABLE);
    set("en");
}

TEST_CASE("Locale default 24h", "[clock_widget][i18n]") {
    REQUIRE_FALSE(helix::locale::locale_default_24h("en"));
    REQUIRE(helix::locale::locale_default_24h("de"));
    REQUIRE(helix::locale::locale_default_24h("fr"));
    REQUIRE(helix::locale::locale_default_24h("es"));
    REQUIRE(helix::locale::locale_default_24h("ru"));
    REQUIRE(helix::locale::locale_default_24h("pt"));
    REQUIRE(helix::locale::locale_default_24h("it"));
    REQUIRE(helix::locale::locale_default_24h("ja"));
    REQUIRE(helix::locale::locale_default_24h("zh"));
    REQUIRE_FALSE(helix::locale::locale_default_24h("ko")); // Korean reads 오전/오후
    REQUIRE(helix::locale::locale_default_24h("en-GB"));    // its own row
    REQUIRE(helix::locale::locale_default_24h("pt-BR"));    // no row: pt's
    REQUIRE_FALSE(helix::locale::locale_default_24h("xx")); // unknown = en default
    REQUIRE_FALSE(helix::locale::locale_default_24h(""));   // empty = en default
}

TEST_CASE_METHOD(HelixTestFixture, "Korean 12-hour times carry 오전/오후", "[clock_widget][i18n]") {
    helix::SystemSettingsManager::instance().set_language("ko");
    helix::locale::locale_set_language("ko");
    CHECK(helix::locale::format_localized_meridiem(false) == "오전");
    CHECK(helix::locale::format_localized_meridiem(true) == "오후");

    CHECK(helix::locale::format_localized_12h_time("5:00", true) == "오후 5:00");
    CHECK(helix::locale::format_localized_12h_time("12:00", false) == "오전 12:00");

    helix::locale::locale_set_language("en");
    CHECK(helix::locale::format_localized_12h_time("5:00", true) == "5:00 PM");
    CHECK(helix::locale::format_localized_meridiem(false) == "AM");
    CHECK(helix::locale::format_localized_meridiem(true) == "PM");
}
