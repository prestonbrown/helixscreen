// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/idle_timer_picker.h"

#include <algorithm>
#include <cmath>

namespace helix::light_hold {

void IdleTimerReading::on_status(std::optional<bool> enabled, std::optional<double> timeout_sec) {
    if (enabled) {
        firmware_enabled_ = *enabled;
        if (!suspended_) {
            shown_enabled_ = *enabled;
        }
    }
    if (timeout_sec) {
        timeout_sec_ = *timeout_sec;
    }
}

void IdleTimerReading::note_pick_while_suspended(int seconds) {
    if (!suspended_) {
        return;
    }
    shown_enabled_ = seconds > 0;
    if (seconds > 0) {
        timeout_sec_ = seconds;
    }
}

IdlePicker build_picker(const IdleTimerReading& reading) {
    IdlePicker picker;
    picker.seconds.push_back(0);
    for (int s : kIdleTimeoutChoicesSec) {
        picker.seconds.push_back(s);
    }
    if (!reading.shown_enabled()) {
        return picker;
    }
    const int timeout = static_cast<int>(std::lround(reading.timeout_sec()));
    auto it = std::find(picker.seconds.begin(), picker.seconds.end(), timeout);
    if (it == picker.seconds.end() && timeout > 0) {
        it = picker.seconds.insert(
            std::upper_bound(picker.seconds.begin() + 1, picker.seconds.end(), timeout), timeout);
    }
    picker.selected = it == picker.seconds.end()
                          ? 0
                          : static_cast<int>(std::distance(picker.seconds.begin(), it));
    return picker;
}

std::vector<std::string> pick_gcodes(const IdleTimer& timer, int seconds,
                                     const IdleTimerReading& reading) {
    if (seconds <= 0) {
        return {timer.disable_gcode};
    }
    std::vector<std::string> gcodes{timer.set_timeout_gcode_prefix + std::to_string(seconds)};
    if (!reading.firmware_enabled() && !reading.suspended()) {
        gcodes.push_back(timer.enable_gcode);
    }
    return gcodes;
}

} // namespace helix::light_hold
