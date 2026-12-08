// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "led/led_devices.h"

#include <cstdint>
#include <functional>
#include <string>

namespace helix::led {

/// The delays the setting offers, in seconds, in dropdown order.
inline constexpr int kChamberLightSleepDelaysSec[] = {60, 300, 600, 1800, 3600};
inline constexpr int kChamberLightSleepDelayCount = 5;
inline constexpr int kChamberLightSleepDefaultDelayIndex = 1;

/// The delay for dropdown index @p index, held to the offered range.
[[nodiscard]] int chamber_light_sleep_delay_sec(int index);

/// Switches the chamber light off a while after the display sleeps and back on
/// when the display wakes.
///
/// It acts only for a light that was on, only while no job holds the machine,
/// and gives the light back only if it is still off: a light the user switched
/// in the meantime is left alone, and so is one this never switched off.
/// Main thread only; the caller supplies the clock.
class ChamberLightSleepFollower {
  public:
    struct Ports {
        std::function<bool()> enabled;
        std::function<int()> delay_sec;
        /// A print is preparing, running or paused.
        std::function<bool()> job_active;
        /// The chamber light's device id; empty when the printer has none.
        std::function<std::string()> light;
        std::function<PowerState(const std::string&)> power;
        std::function<void(const std::string&, bool on)> set_power;
    };

    explicit ChamberLightSleepFollower(Ports ports);

    /// The display went to sleep (true) or woke (false).
    void on_display_sleep(bool sleeping, uint32_t now_ms);

    /// Switches the light off once the delay has passed since the sleep began.
    /// One attempt per sleep: a job or an unknown light state at that moment
    /// leaves the light alone until the next sleep.
    void tick(uint32_t now_ms);

    /// Whether this switched the light off and has not yet given it back.
    [[nodiscard]] bool holding_light_off() const {
        return !held_light_.empty();
    }

  private:
    Ports ports_;
    bool armed_ = false;
    uint32_t sleep_began_ms_ = 0;
    std::string held_light_;
};

} // namespace helix::led
