// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/chamber_light_sleep.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

namespace helix::led {

namespace {
/// The shortest wait before a heating printer is looked at again.
constexpr int kHeatingRecheckSec = 60;
} // namespace

int chamber_light_sleep_delay_sec(int index) {
    return kChamberLightSleepDelaysSec[std::clamp(index, 0, kChamberLightSleepDelayCount - 1)];
}

ChamberLightSleepFollower::ChamberLightSleepFollower(Ports ports) : ports_(std::move(ports)) {}

void ChamberLightSleepFollower::on_display_sleep(bool sleeping) {
    if (sleeping) {
        if (!ports_.enabled()) {
            return;
        }
        armed_ = true;
        ports_.schedule(static_cast<uint32_t>(std::max(0, ports_.delay_sec())) * 1000u);
        return;
    }
    if (armed_) {
        armed_ = false;
        ports_.cancel();
    }
    if (held_light_.empty()) {
        return;
    }
    const std::string light = std::move(held_light_);
    held_light_.clear();
    if (ports_.power(light) != PowerState::Off) {
        spdlog::debug("[ChamberLightSleep] {} changed while the display slept; leaving it", light);
        return;
    }
    spdlog::info("[ChamberLightSleep] Display woke; restoring {}", light);
    ports_.restore(light, held_look_);
}

void ChamberLightSleepFollower::on_setting_changed() {
    if (armed_ && !ports_.enabled()) {
        armed_ = false;
        ports_.cancel();
    }
}

void ChamberLightSleepFollower::fire() {
    if (!armed_) {
        return;
    }
    armed_ = false;
    if (!ports_.enabled() || ports_.printer_busy() || ports_.light_held()) {
        return;
    }
    if (ports_.heating()) {
        armed_ = true;
        ports_.schedule(static_cast<uint32_t>(std::max(kHeatingRecheckSec, ports_.delay_sec())) *
                        1000u);
        return;
    }
    const std::string light = ports_.light();
    if (light.empty() || ports_.power(light) != PowerState::On) {
        return;
    }
    spdlog::info("[ChamberLightSleep] Display asleep and the printer is idle; switching {} off",
                 light);
    held_light_ = light;
    held_look_ = ports_.capture(light);
    ports_.switch_off(light);
}

} // namespace helix::led
