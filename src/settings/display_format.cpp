// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "display_format.h"

#include "display_settings_manager.h"
#include "format_utils.h"
#include "i18n_plural.h"
#include "locale_formats.h"
#include "lvgl.h"

#include <cstdio>
#include <ctime>

namespace helix::display_format {

std::string format_layer_z(int z_centimm) {
    if (z_centimm <= 0)
        return {};
    char buf[24];
    snprintf(buf, sizeof(buf), "· %.1fmm", z_centimm / 100.0);
    return buf;
}

std::string format_layer_progress_compact(int current, int total, bool accurate, int z_centimm) {
    const char* marker = accurate ? "" : "~";
    char buf[64];
    if (total > 0) {
        snprintf(buf, sizeof(buf), "%s%d / %d", marker, current, total);
    } else {
        snprintf(buf, sizeof(buf), "%s%d", marker, current);
    }

    std::string out(buf);
    const std::string z = format_layer_z(z_centimm);
    if (!z.empty())
        out += " " + z;
    return out;
}

std::string format_print_time(int minutes) {
    return helix::format::duration_from_minutes(minutes);
}

std::string format_filament_weight(float grams) {
    char buf[32];
    if (grams < 1.0f) {
        snprintf(buf, sizeof(buf), "%.1f g", grams);
    } else if (grams < 10.0f) {
        snprintf(buf, sizeof(buf), "%.1f g", grams);
    } else {
        snprintf(buf, sizeof(buf), "%.0f g", grams);
    }
    return std::string(buf);
}

std::string format_layer_count(uint32_t layer_count) {
    if (layer_count == 0) {
        return helix::format::UNAVAILABLE;
    }
    char buf[48];
    snprintf(buf, sizeof(buf), ui::tr_plural("1 layer", "%u layers", layer_count), layer_count);
    return std::string(buf);
}

std::string format_print_height(double height_mm) {
    if (height_mm <= 0.0) {
        return helix::format::UNAVAILABLE;
    }
    char buf[32];
    if (height_mm < 1.0) {
        snprintf(buf, sizeof(buf), "%.2f mm", height_mm);
    } else if (height_mm < 10.0) {
        snprintf(buf, sizeof(buf), "%.1f mm", height_mm);
    } else {
        snprintf(buf, sizeof(buf), "%.0f mm", height_mm);
    }
    return std::string(buf);
}

std::string format_layer_height(double height_mm) {
    if (height_mm <= 0.0) {
        return helix::format::UNAVAILABLE;
    }
    char buf[32];
    helix::format::format_distance_mm(height_mm, 2, buf, sizeof(buf));
    return std::string(buf);
}

std::string format_layer_stack(uint32_t layer_count, double layer_height_mm) {
    if (layer_count == 0 || layer_height_mm <= 0.0) {
        return layer_count == 0 ? format_layer_height(layer_height_mm)
                                : format_layer_count(layer_count);
    }
    return std::to_string(layer_count) + " × " + format_layer_height(layer_height_mm);
}

std::string format_file_size(size_t bytes) {
    char buf[32];
    if (bytes < 1024) {
        snprintf(buf, sizeof(buf), "%zu B", bytes);
    } else if (bytes < 1024 * 1024) {
        double kb = bytes / 1024.0;
        snprintf(buf, sizeof(buf), "%.1f KB", kb);
    } else if (bytes < 1024 * 1024 * 1024) {
        double mb = bytes / (1024.0 * 1024.0);
        snprintf(buf, sizeof(buf), "%.1f MB", mb);
    } else {
        double gb = bytes / (1024.0 * 1024.0 * 1024.0);
        snprintf(buf, sizeof(buf), "%.2f GB", gb);
    }
    return std::string(buf);
}

// The 12H/24H decision lives here only, so every time shape follows the same
// setting.
enum class TimeShape { Minutes, Seconds, MinutesNoPeriod };

static const char* get_time_format_string(TimeShape shape) {
    TimeFormat format = DisplaySettingsManager::instance().get_time_format();
    // %I = hour (01-12, zero-padded) — POSIX standard, works on musl and glibc.
    // format_time_as() strips the leading zero for cleaner display.
    // NOTE: %l (space-padded hour) is a GNU extension NOT supported by musl libc,
    // which produces empty strings on K1C (MIPS/musl) and other musl-based targets.
    if (format == TimeFormat::HOUR_12) {
        return shape == TimeShape::Seconds ? "%I:%M:%S" : "%I:%M";
    }
    return shape == TimeShape::Seconds ? "%H:%M:%S" : "%H:%M";
}

static std::string format_time_as(const struct tm* tm_info, TimeShape shape) {
    if (!tm_info) {
        return helix::format::UNAVAILABLE;
    }

    const bool format_is_12h =
        DisplaySettingsManager::instance().get_time_format() == TimeFormat::HOUR_12;
    char buf[16];
    strftime(buf, sizeof(buf), get_time_format_string(shape), tm_info);

    std::string result(buf);
    if (format_is_12h && shape != TimeShape::MinutesNoPeriod) {
        // The marker comes from the active language, not libc's %p, which is English or empty
        // where the C library has no locale for it.
        result += ' ';
        result += helix::locale::format_localized_meridiem(tm_info->tm_hour >= 12);
    }
    // Strip leading zero only for 12H format (%I produces "01"-"12")
    // 24H "08:30" should keep the zero
    if (format_is_12h && !result.empty() && result[0] == '0') {
        result.erase(0, 1);
    }
    return result;
}

std::string format_time(const struct tm* tm_info) {
    return format_time_as(tm_info, TimeShape::Minutes);
}

std::string format_time_with_seconds(const struct tm* tm_info) {
    return format_time_as(tm_info, TimeShape::Seconds);
}

std::string format_time_short(const struct tm* tm_info) {
    return format_time_as(tm_info, TimeShape::MinutesNoPeriod);
}

// Applies a struct-tm formatter to a timestamp in local time; "Unknown" when
// the timestamp cannot be converted.
template <typename Formatter>
static std::string format_local_time(time_t timestamp, Formatter format) {
    struct tm tm_buf;
    const struct tm* timeinfo = localtime_r(&timestamp, &tm_buf);
    if (!timeinfo) {
        return "Unknown";
    }
    return format(timeinfo);
}

std::string format_modified_date(time_t timestamp) {
    return format_local_time(timestamp, locale::format_localized_modified_date);
}

std::string format_short_date(time_t timestamp) {
    return format_local_time(timestamp, locale::format_localized_short_date);
}

std::string format_month_day(time_t timestamp) {
    return format_local_time(timestamp, locale::format_localized_month_day);
}

std::string format_time(time_t timestamp) {
    return format_local_time(timestamp,
                             [](const struct tm* tm_info) { return format_time(tm_info); });
}

std::string format_relative_time(uint64_t elapsed_ms) {
    if (elapsed_ms < 60000) { // < 1 min
        return lv_tr("Just now");
    }
    if (elapsed_ms < 3600000) { // < 1 hour
        const auto mins = static_cast<unsigned long>(elapsed_ms / 60000);
        char buf[48];
        snprintf(buf, sizeof(buf), ui::tr_plural("1 min ago", "%lu min ago", mins), mins);
        return buf;
    }
    if (elapsed_ms < 86400000) { // < 1 day
        const auto hours = static_cast<unsigned long>(elapsed_ms / 3600000);
        char buf[48];
        snprintf(buf, sizeof(buf), ui::tr_plural("1 hour ago", "%lu hours ago", hours), hours);
        return buf;
    }
    const auto days = static_cast<unsigned long>(elapsed_ms / 86400000);
    char buf[48];
    snprintf(buf, sizeof(buf), ui::tr_plural("1 day ago", "%lu days ago", days), days);
    return buf;
}

std::string format_uptime(int total_seconds) {
    constexpr int kSecondsPerDay = 24 * 60 * 60;
    std::string span;
    if (total_seconds < 0) {
        span = "--";
    } else if (total_seconds < kSecondsPerDay) {
        span = helix::format::duration(total_seconds);
    } else {
        char days_buf[32];
        snprintf(days_buf, sizeof(days_buf), lv_tr("%dd %dh"), total_seconds / kSecondsPerDay,
                 (total_seconds % kSecondsPerDay) / 3600);
        span = days_buf;
    }
    char buf[64];
    snprintf(buf, sizeof(buf), lv_tr("Up: %s"), span.c_str());
    return buf;
}

} // namespace helix::display_format
