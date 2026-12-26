// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dryer_request.h"

#include "ams_dryer.h"
#include "core/temperature_units.h"
#include "lvgl.h"

#include <spdlog/fmt/fmt.h>

#include <cmath>
#include <string>

namespace helix {

bool dryer_temp_in_range(const DryerLimits& limits, float temp_c) {
    if (!std::isfinite(temp_c) || temp_c <= 0.0f) {
        return false;
    }
    if (limits.min_temp_c > 0.0f && temp_c < limits.min_temp_c) {
        return false;
    }
    return temp_c <= limits.ceiling_c();
}

DryerRequestVerdict classify_dryer_request(const DryerLimits& limits, float temp_c,
                                           int duration_min) {
    if (!dryer_temp_in_range(limits, temp_c)) {
        return {DryerRefusal::Temperature, temp_c, duration_min};
    }
    if (duration_min <= 0 || duration_min > limits.max_duration_min) {
        return {DryerRefusal::Duration, temp_c, duration_min};
    }
    return {DryerRefusal::None, temp_c, duration_min};
}

AmsError dryer_refusal_error(const DryerRequestVerdict& verdict, const DryerLimits& limits) {
    switch (verdict.refusal) {
    case DryerRefusal::Temperature:
        return AmsError(
            AmsResult::COMMAND_FAILED,
            "Temperature out of range: " + std::to_string(verdict.temp_c),
            lv_tr("Invalid temperature"),
            fmt::format(lv_tr("Set temperature between {} and {}"),
                        units::format_display_temp(static_cast<int>(limits.min_temp_c)),
                        units::format_display_temp(static_cast<int>(limits.ceiling_c()))));
    case DryerRefusal::Duration:
        return AmsError(
            AmsResult::COMMAND_FAILED,
            "Duration out of range: " + std::to_string(verdict.duration_min),
            lv_tr("Invalid duration"),
            fmt::format(lv_tr("Set duration between 1 and {} minutes"), limits.max_duration_min));
    case DryerRefusal::None:
        break;
    }
    return AmsErrorHelper::success();
}

DryerCountdown dryer_countdown(std::time_t end_epoch, std::time_t now) {
    const int remaining = static_cast<int>((end_epoch - now) / 60);
    return {remaining > 0 ? remaining : 0, remaining > 0};
}

} // namespace helix
