// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "led/chamber_light_sleep.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <utility>

namespace helix::led {

namespace {
/// The longest wait between two looks at the printer.
constexpr int kLookSec = 60;
} // namespace

int chamber_light_sleep_delay_sec(int index) {
    return kChamberLightSleepDelaysSec[std::clamp(index, 0, kChamberLightSleepDelayCount - 1)];
}

ChamberLightSleepFollower::ChamberLightSleepFollower(Ports ports) : ports_(std::move(ports)) {}

bool ChamberLightSleepFollower::blocked() const {
    return ports_.printer_busy() || ports_.heating() || ports_.light_held();
}

void ChamberLightSleepFollower::start_delay() {
    remaining_sec_ = std::max(0, ports_.delay_sec());
    schedule_look();
}

void ChamberLightSleepFollower::schedule_look() {
    step_sec_ = std::min(kLookSec, remaining_sec_);
    ports_.schedule(static_cast<uint32_t>(step_sec_) * 1000u);
}

void ChamberLightSleepFollower::on_screen_in_use(bool in_use) {
    in_use_ = in_use;
    if (!in_use) {
        if (!ports_.enabled()) {
            return;
        }
        armed_ = true;
        blocked_ = blocked();
        if (blocked_) {
            ports_.schedule(kLookSec * 1000u);
        } else {
            start_delay();
        }
        return;
    }
    if (armed_) {
        armed_ = false;
        ports_.cancel();
    }
    give_back(/*fade=*/true);
}

void ChamberLightSleepFollower::owe(const std::string& light, const LightLook& look) {
    held_light_ = light;
    held_look_ = look;
    on_printer_update();
}

void ChamberLightSleepFollower::on_printer_update() {
    if (in_use_) {
        give_back(/*fade=*/false);
    }
}

void ChamberLightSleepFollower::give_back(bool fade) {
    if (held_light_.empty() || !ports_.can_restore()) {
        return;
    }
    const PowerState power = ports_.power(held_light_);
    if (power == PowerState::Unknown) {
        return;
    }
    const std::string light = std::move(held_light_);
    held_light_.clear();
    ports_.save_owed({}, {});
    if (power != PowerState::Off) {
        spdlog::debug("[ChamberLightSleep] {} changed while the screen was not in use; leaving it",
                      light);
        return;
    }
    spdlog::info("[ChamberLightSleep] Screen back in use; restoring {}", light);
    ports_.restore(light, held_look_, fade);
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
    if (!ports_.enabled()) {
        return;
    }
    if (blocked()) {
        blocked_ = true;
        armed_ = true;
        ports_.schedule(kLookSec * 1000u);
        return;
    }
    if (blocked_) {
        blocked_ = false;
        armed_ = true;
        start_delay();
        return;
    }
    remaining_sec_ -= step_sec_;
    if (remaining_sec_ > 0) {
        armed_ = true;
        schedule_look();
        return;
    }
    const std::string light = ports_.light();
    if (light.empty() || ports_.power(light) != PowerState::On) {
        return;
    }
    spdlog::info("[ChamberLightSleep] Screen not in use and the printer is idle; switching {} off",
                 light);
    held_light_ = light;
    held_look_ = ports_.capture(light);
    ports_.save_owed(held_light_, held_look_);
    ports_.switch_off(light);
}

} // namespace helix::led
