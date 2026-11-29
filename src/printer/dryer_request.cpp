// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "dryer_request.h"

#include "ams_dryer.h"
#include "core/temperature_units.h"
#include "lvgl.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <string>

namespace helix {

DryerRequestVerdict classify_dryer_request(const DryerLimits& limits, float temp_c,
                                           int duration_min, DryerRequestPolicy policy) {
    if (policy == DryerRequestPolicy::Clamp) {
        return {DryerRefusal::None, clamp_dryer_temp(temp_c, limits.min_temp_c, limits.max_temp_c),
                std::min(std::max(duration_min, 1), limits.max_duration_min)};
    }
    // Written so a NaN fails the range test instead of slipping past both bounds.
    if (!(temp_c >= limits.min_temp_c && temp_c <= limits.max_temp_c)) {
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
                        units::format_display_temp(static_cast<int>(limits.max_temp_c))));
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

std::pair<float, int> restart_request(const DryerInfo& dryer, float temp_c, int duration_min) {
    const float temp = temp_c < 0 ? dryer.target_temp_c : temp_c;
    // A temperature change restarts the cycle, so it must restart on what is
    // left. Reusing the session length would silently hand back time served.
    const int duration = duration_min >= 0
                             ? duration_min
                             : (dryer.remaining_min > 0 ? dryer.remaining_min : dryer.duration_min);
    return {temp, duration};
}

AmsError restart_drying(IDryer& dryer, float temp_c, int duration_min, int fan_pct, int unit) {
    auto err = dryer.stop_drying(unit);
    if (!err.success()) {
        return err;
    }
    const auto [target_temp, target_duration] =
        restart_request(dryer.get_dryer_info(unit), temp_c, duration_min);
    return dryer.start_drying(target_temp, target_duration, fan_pct, unit);
}

DryerCountdown dryer_countdown(std::time_t end_epoch, std::time_t now) {
    const int remaining = static_cast<int>((end_epoch - now) / 60);
    return {remaining > 0 ? remaining : 0, remaining > 0};
}

} // namespace helix
