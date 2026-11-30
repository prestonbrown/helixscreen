// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dryer_text.h"

#include "core/temperature_units.h"
#include "core/text_io.h"
#include "filament_database.h"
#include "format_utils.h"
#include "lvgl.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

namespace helix {

namespace {

bool is_compat_group(std::string_view name) {
    const auto all = filament::materials();
    return all && std::any_of(all->begin(), all->end(), [name](const auto& m) {
               return m.compat_group && std::string_view(m.compat_group) == name;
           });
}

} // namespace

std::string drying_preset_display_name(std::string_view name) {
    if (!is_compat_group(name)) {
        return std::string(name);
    }
    if (name == "HIGH_TEMP") {
        return lv_tr("High-temp");
    }
    std::string shown(name);
    std::replace(shown.begin(), shown.end(), '_', '/');
    return shown;
}

std::string drying_preset_label(std::string_view name, float temp_c, int minutes) {
    return fmt::format("{}{}{}{}{}h", drying_preset_display_name(name), kDryingTextSeparator,
                       units::format_display_temp(static_cast<int>(std::lround(temp_c))),
                       kDryingTextSeparator, format_duration_hours(minutes));
}

std::string drying_time_left_text(int remaining_min) {
    return format::duration_remaining(std::max(remaining_min, 0) * 60);
}

std::string drying_cycle_text(float current_c, float target_c, int remaining_min) {
    const int current = static_cast<int>(std::lround(current_c));
    std::string text =
        target_c > 0.0f
            ? fmt::format("{}/{}", units::to_display_temp_whole(current),
                          units::format_display_temp(static_cast<int>(std::lround(target_c))))
            : units::format_display_temp(current);
    if (remaining_min > 0) {
        text += kDryingTextSeparator;
        text += drying_time_left_text(remaining_min);
    }
    return text;
}

std::string format_duration_hours(int minutes) {
    if (minutes % 60 == 0) {
        return std::to_string(minutes / 60);
    }
    char buf[24];
    snprintf(buf, sizeof(buf), "%.2f", minutes / 60.0);
    std::string text = buf;
    while (text.back() == '0') {
        text.pop_back();
    }
    return text;
}

std::optional<int> parse_duration_hours(const char* text) {
    if (!text || !text[0]) {
        return std::nullopt;
    }
    const std::optional<double> hours = text_io::parse_double(text);
    if (!hours || !(*hours > 0.0)) {
        return std::nullopt;
    }
    // Far past any dryer's ceiling, which the caller clamps to; bounded so the
    // conversion cannot overflow.
    constexpr double kMaxHours = 1.0e5;
    const long minutes = std::lround(std::min(*hours, kMaxHours) * 60.0);
    if (minutes <= 0) {
        return std::nullopt;
    }
    return static_cast<int>(minutes);
}

} // namespace helix
