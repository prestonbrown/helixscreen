// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_widget_size_clock.cpp
 * @brief clock picks its mode from physical pixels on width and height, not colspan/rowspan.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "display_settings_manager.h"
#include "panel_widget_size.h"
#include "src/ui/panel_widgets/clock_widget.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::widget_size;

namespace {
/// The clock instance's size-mode subject.
int clock_size_mode(const ClockWidget& widget) {
    auto* subject = lv_xml_get_subject(nullptr, widget.size_subject_name().c_str());
    REQUIRE(subject != nullptr);
    return lv_subject_get_int(subject);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "clock mode follows pixels on both axes, not spans",
                 "[widget_size][clock]") {
    require_font_tokens_distinct();

    PanelWidgetHarness<ClockWidget> h(test_screen(), "clock");
    lv_obj_t* time_label = h.child("clock_time");
    lv_obj_t* date_label = h.child("clock_date");
    lv_obj_t* uptime_label = h.child("clock_uptime");
    REQUIRE(time_label != nullptr);
    REQUIRE(date_label != nullptr);
    REQUIRE(uptime_label != nullptr);

    // Where the uptime sits: off, on the date's line, below it, or right under it.
    enum class Uptime { Off, Beside, Below, Under };
    struct Row {
        const char* name;
        int colspan, rowspan, width, height, mode;
        const char *time_font, *date_font; // nullptr: not this row's concern
        Uptime uptime;
    };
    const int short_h = h_tall() - 1;
    const Row rows[] = {
        {"time only", 4, 4, 40, short_h, 0, nullptr, "font_body", Uptime::Off},
        {"date wherever it fits", 3, 2, w_normal() - 1, short_h, 1, nullptr, nullptr, Uptime::Off},
        // Width alone cannot promote a short box to mode 3.
        {"wide row", 1, 1, w_wide(), short_h, 4, "font_heading", "font_body", Uptime::Beside},
        {"expanded", 1, 1, w_normal(), h_tall(), 2, "font_heading", "font_body", Uptime::Under},
        {"large", 1, 1, w_wide(), h_tall(), 3, "font_xl", "font_heading", Uptime::Under},
        {"short two columns", 2, 1, w_normal(), short_h, 2, nullptr, nullptr, Uptime::Below},
        {"short one column", 1, 1, w_normal() - 1, short_h, 1, nullptr, nullptr, Uptime::Off},
        {"beside wins over stacking", 2, 1, w_wide(), short_h, 4, nullptr, nullptr, Uptime::Beside},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        h.resize(row.colspan, row.rowspan, row.width, row.height);
        CHECK(clock_size_mode(h.widget()) == row.mode);
        if (row.time_font) {
            CHECK(lv_obj_get_style_text_font(time_label, LV_PART_MAIN) ==
                  theme_manager_get_font(row.time_font));
        }
        if (row.date_font) {
            CHECK(lv_obj_get_style_text_font(date_label, LV_PART_MAIN) ==
                  theme_manager_get_font(row.date_font));
        }
        if (row.mode > 0) {
            CHECK_FALSE(lv_obj_is_hidden(date_label));
        }
        CHECK(lv_obj_is_hidden(uptime_label) == (row.uptime == Uptime::Off));
        if (row.uptime == Uptime::Off) {
            continue;
        }
        lv_area_t date_area, uptime_area, box_area;
        lv_obj_get_coords(date_label, &date_area);
        lv_obj_get_coords(uptime_label, &uptime_area);
        lv_obj_get_coords(h.root(), &box_area);
        if (row.uptime == Uptime::Beside) {
            CHECK(uptime_area.x1 >= date_area.x2);
            CHECK(uptime_area.y1 < date_area.y2);
            CHECK(date_area.y1 < uptime_area.y2);
            CHECK(date_area.x1 >= box_area.x1);
            CHECK(uptime_area.x2 <= box_area.x2);
        } else {
            CHECK(uptime_area.y1 > date_area.y1);
            CHECK(uptime_area.y2 <= box_area.y2);
            if (row.uptime == Uptime::Under) {
                CHECK(uptime_area.y1 == date_area.y2 + 1);
            }
        }
    }
}

namespace {
/// The time label the tile shows: the full time or the one without its AM/PM marker.
lv_obj_t* shown_time(PanelWidgetHarness<ClockWidget>& h) {
    lv_obj_t* full = h.child("clock_time");
    lv_obj_t* short_time = h.child("clock_time_short");
    REQUIRE(full != nullptr);
    REQUIRE(short_time != nullptr);
    REQUIRE(lv_obj_is_hidden(full) != lv_obj_is_hidden(short_time));
    return lv_obj_is_hidden(full) ? short_time : full;
}

int lines_drawn(lv_obj_t* label) {
    lv_obj_update_layout(label);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    return lv_obj_get_content_height(label) / lv_font_get_line_height(font);
}
} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a compact clock keeps the time on one line, dropping AM/PM only when it must",
                 "[widget_size][clock]") {
    auto& display = DisplaySettingsManager::instance();
    const TimeFormat saved_format = display.get_time_format();
    display.set_time_format(TimeFormat::HOUR_12);
    PanelWidgetHarness<ClockWidget> h(test_screen(), "clock");

    // One grid track at 800x480: "12:58 PM" fits no compact font across it.
    h.resize(1, 1, 54, 54);
    REQUIRE(clock_size_mode(h.widget()) == 0);
    CHECK(shown_time(h) == h.child("clock_time_short"));
    CHECK(lines_drawn(shown_time(h)) == 1);

    // A short box wide enough for the full time keeps its AM/PM marker.
    h.resize(2, 1, 140, 30);
    REQUIRE(clock_size_mode(h.widget()) == 0);
    CHECK(shown_time(h) == h.child("clock_time"));
    CHECK(lines_drawn(shown_time(h)) == 1);

    // A track narrowed by a roomy theme gap still shows the time in a readable
    // font, above the smallest.
    for (int w = 46; w <= 56; w += 2) {
        INFO("track width " << w);
        h.resize(1, 1, w, w);
        REQUIRE(clock_size_mode(h.widget()) == 0);
        CHECK(lv_obj_get_style_text_font(shown_time(h), LV_PART_MAIN) !=
              theme_manager_get_font("font_xs"));
    }

    display.set_time_format(saved_format);
}
