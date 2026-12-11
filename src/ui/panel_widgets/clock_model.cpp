// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "clock_model.h"

#include "core/file_io.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "core/timer_guard.h"
#include "display_format.h"
#include "helix/ui/text_metrics.h"
#include "locale_formats.h"
#include "lvgl/lvgl.h"
#include "subject_debug_registry.h"
#include "widget_subjects.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <optional>
#include <string>

namespace helix {

namespace {

constexpr uint32_t kClockUpdateIntervalMs = 1000;

Subject s_time_subject;
char s_time_buffer[32];

Subject s_time_short_subject;
char s_time_short_buffer[32];

Subject s_date_subject;
char s_date_buffer[32];

Subject s_uptime_subject;
char s_uptime_buffer[64];

WidgetSubjects s_subjects{"ClockWidgetSubjects"};

lv_timer_t* s_tick = nullptr;
int s_tick_holders = 0;

/// Read system uptime from /proc/uptime and format it for the tile
void format_uptime(char* buf, size_t buf_size) {
    const std::optional<std::string> line = text_io::read_first_line("/proc/uptime");
    const std::optional<double> parsed =
        line ? text_io::parse_leading<double>(*line) : std::nullopt;
    const int uptime_secs = parsed ? static_cast<int>(*parsed) : -1;
    std::snprintf(buf, buf_size, "%s", display_format::format_uptime(uptime_secs).c_str());
}

void on_tick(lv_timer_t*) {
    clock_model_refresh();
}

} // namespace

void clock_model_init_subjects() {
    s_subjects.ensure_init([] {
        // Time text (e.g. "2:30 PM" or "14:30")
        s_time_subject.init_string(s_time_buffer, nullptr, sizeof(s_time_buffer), "--:--");
        s_subjects.publish("clock_time_text", &s_time_subject);
        HELIX_SUBJECT_DEBUG_REGISTER(&s_time_subject, "clock_time_text", LV_SUBJECT_TYPE_STRING);

        // Time without the AM/PM marker (e.g. "2:30" or "14:30"), for a tile too narrow for it
        s_time_short_subject.init_string(s_time_short_buffer, nullptr, sizeof(s_time_short_buffer),
                                         "--:--");
        s_subjects.publish("clock_time_short_text", &s_time_short_subject);
        HELIX_SUBJECT_DEBUG_REGISTER(&s_time_short_subject, "clock_time_short_text",
                                     LV_SUBJECT_TYPE_STRING);

        // Date text (e.g. "Fri, Feb 28")
        s_date_subject.init_string(s_date_buffer, nullptr, sizeof(s_date_buffer), "");
        s_subjects.publish("clock_date_text", &s_date_subject);
        HELIX_SUBJECT_DEBUG_REGISTER(&s_date_subject, "clock_date_text", LV_SUBJECT_TYPE_STRING);

        // Uptime text (e.g. "Up: 3d 14h")
        s_uptime_subject.init_string(s_uptime_buffer, nullptr, sizeof(s_uptime_buffer), "");
        s_subjects.publish("clock_uptime_text", &s_uptime_subject);
        HELIX_SUBJECT_DEBUG_REGISTER(&s_uptime_subject, "clock_uptime_text",
                                     LV_SUBJECT_TYPE_STRING);

        spdlog::debug("[ClockModel] Subjects initialized");
    });
}

void clock_model_refresh() {
    // The subjects die with the rest at teardown; a tick that lands after them writes nothing.
    if (!s_time_subject.is_live()) {
        return;
    }
    time_t now = time(nullptr);
    struct tm tm_buf;
    struct tm* tm_info = localtime_r(&now, &tm_buf);

    if (tm_info) {
        // Time in the user's preferred format (12h/24h)
        lv_subject_set_string(&s_time_subject, display_format::format_time(tm_info).c_str());
        lv_subject_set_string(&s_time_short_subject,
                              display_format::format_time_short(tm_info).c_str());
        lv_subject_set_string(&s_date_subject, locale::format_localized_date(tm_info).c_str());
    }

    char uptime_buf[64];
    format_uptime(uptime_buf, sizeof(uptime_buf));
    lv_subject_set_string(&s_uptime_subject, uptime_buf);
}

void clock_model_hold_ticking() {
    if (s_tick_holders++ == 0 && lv_is_initialized()) {
        s_tick = lv_timer_create(on_tick, kClockUpdateIntervalMs, nullptr);
        spdlog::debug("[ClockModel] Started clock timer ({}ms interval)", kClockUpdateIntervalMs);
    }
}

void clock_model_release_ticking() {
    if (s_tick_holders == 0) {
        return;
    }
    if (--s_tick_holders == 0 && s_tick) {
        ui::lv_timer_cancel_safe(s_tick);
        s_tick = nullptr;
        spdlog::debug("[ClockModel] Stopped clock timer");
    }
}

bool clock_model_ticking() {
    return s_tick != nullptr;
}

int clock_widest_time_px(const lv_font_t* font, std::string (*format)(const struct tm*)) {
    struct tm t {};
    t.tm_min = 58;
    int widest = 0;
    for (int hour = 0; hour < 24; ++hour) {
        t.tm_hour = hour;
        widest =
            std::max(widest, static_cast<int>(helix::ui::text_width(format(&t).c_str(), font)));
    }
    return widest;
}

} // namespace helix
