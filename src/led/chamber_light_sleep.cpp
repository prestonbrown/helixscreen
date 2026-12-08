// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/chamber_light_sleep.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

namespace helix::led {

int chamber_light_sleep_delay_sec(int index) {
    return kChamberLightSleepDelaysSec[std::clamp(index, 0, kChamberLightSleepDelayCount - 1)];
}

ChamberLightSleepFollower::ChamberLightSleepFollower(Ports ports) : ports_(std::move(ports)) {}

void ChamberLightSleepFollower::on_display_sleep(bool sleeping, uint32_t now_ms) {
    if (sleeping) {
        armed_ = ports_.enabled && ports_.enabled();
        sleep_began_ms_ = now_ms;
        return;
    }
    armed_ = false;
    if (held_light_.empty()) {
        return;
    }
    const std::string light = std::move(held_light_);
    held_light_.clear();
    if (ports_.power(light) != PowerState::Off) {
        spdlog::debug("[ChamberLightSleep] {} changed while the display slept; leaving it", light);
        return;
    }
    spdlog::info("[ChamberLightSleep] Display woke; switching {} back on", light);
    ports_.set_power(light, true);
}

void ChamberLightSleepFollower::tick(uint32_t now_ms) {
    if (!armed_) {
        return;
    }
    const uint32_t delay_ms = static_cast<uint32_t>(std::max(0, ports_.delay_sec())) * 1000u;
    if (static_cast<uint32_t>(now_ms - sleep_began_ms_) < delay_ms) {
        return;
    }
    armed_ = false;
    if (!ports_.enabled() || ports_.job_active()) {
        return;
    }
    const std::string light = ports_.light();
    if (light.empty() || ports_.power(light) != PowerState::On) {
        return;
    }
    spdlog::info("[ChamberLightSleep] Display asleep for {}s and the printer is idle; "
                 "switching {} off",
                 delay_ms / 1000, light);
    held_light_ = light;
    ports_.set_power(light, false);
}

} // namespace helix::led
