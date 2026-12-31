// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "led/led_devices.h"

#include <cstdint>
#include <functional>
#include <string>

namespace helix::led {

/// The delays the setting offers, in seconds, in dropdown order.
inline constexpr int kChamberLightSleepDelaysSec[] = {0, 60, 300, 600, 1800, 3600};
inline constexpr int kChamberLightSleepDelayCount = 6;
inline constexpr int kChamberLightSleepDefaultDelayIndex = 2;

/// The delay for dropdown index @p index, held to the offered range.
[[nodiscard]] int chamber_light_sleep_delay_sec(int index);

/// Switches the chamber light off a while after the screen leaves use (dimmed, under a
/// screensaver or asleep) and back on when it returns.
///
/// It acts only for a light that was on, and only once the printer has been idle and nothing
/// has held the light for the whole delay: while either is not so it looks again every minute,
/// then counts the delay from the start. It gives the light back only if it is still off: a
/// light the user switched in the meantime is left alone, and so is one this never switched off.
/// What comes back is the look the light had (a strip's color and its effects).
/// A light it owes is kept through save_owed(), so an app that restarts while the light is
/// off still gives it back: owe() hands it over again.
/// Main thread only. The timer is the caller's: schedule() arms a one-shot that
/// calls fire(), and cancel() drops it.
class ChamberLightSleepFollower {
  public:
    struct Ports {
        std::function<bool()> enabled;
        std::function<int()> delay_sec;
        /// A print is preparing, running or paused, or Klipper reports itself busy.
        std::function<bool()> printer_busy;
        /// A nozzle, bed or chamber heater has a target, as in a heat soak before a print.
        std::function<bool()> heating;
        /// Something holds the light on (helix::light_hold): after a stopped print, or
        /// in service mode.
        std::function<bool()> light_held;
        /// The chamber light's device id; empty when the printer has none.
        std::function<std::string()> light;
        std::function<PowerState(const std::string&)> power;
        /// The printer the owed light belongs to is connected and accepts commands.
        std::function<bool()> can_restore;
        std::function<LightLook(const std::string&)> capture;
        std::function<void(const std::string&)> switch_off;
        std::function<void(const std::string&, const LightLook&, bool fade)> restore;
        /// Keeps the light that is owed and its look; an empty id means none is.
        std::function<void(const std::string&, const LightLook&)> save_owed;
        std::function<void(uint32_t delay_ms)> schedule;
        std::function<void()> cancel;
    };

    explicit ChamberLightSleepFollower(Ports ports);

    /// The screen came back into use (true) or left it (false). Told once per change.
    void on_screen_in_use(bool in_use);

    /// What save_owed() kept for the printer now connected; empty when nothing is owed.
    void owe(const std::string& light, const LightLook& look);

    /// The printer reported its lights, or accepts commands again: gives back a light that
    /// waited for either.
    void on_printer_update();

    /// The setting changed: turning it off drops a pending switch-off.
    void on_setting_changed();

    /// The scheduled wait has passed. Switches the light off once the delay has run on an
    /// idle printer; an unknown light state, no light or one already off ends the attempt.
    void fire();

    /// Whether this switched the light off and has not yet given it back.
    [[nodiscard]] bool holding_light_off() const {
        return !held_light_.empty();
    }

  private:
    /// A job, a heater target or a hold: the light stays on.
    [[nodiscard]] bool blocked() const;
    void start_delay();
    /// Restores the owed light if it is still off; stays owed while its state is unknown or the
    /// printer cannot take the command.
    /// @p fade only on a wake: after a reconnect a status frame from before the command can
    /// still arrive, and a fade gives way to a light that reports another state.
    void give_back(bool fade);
    /// Arms the timer for the next look, at most a minute into what is left of the delay.
    void schedule_look();

    Ports ports_;
    bool in_use_ = true;
    bool armed_ = false;
    bool blocked_ = false; ///< the last look found the printer not idle
    int remaining_sec_ = 0;
    int step_sec_ = 0; ///< the wait the timer is armed for
    std::string held_light_;
    LightLook held_look_;
};

} // namespace helix::led
