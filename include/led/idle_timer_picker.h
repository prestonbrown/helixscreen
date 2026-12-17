// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The "Turn off when idle" picker for a firmware's own idle light timer.
//
// The firmware's `enabled` and `timeout` are the truth; the picker maps them to a row
// and a pick back to G-code. Which firmware has such a timer, and its commands, is
// light_hold::idle_timer() (the provider table); nothing here names a firmware.

#include "led/light_hold.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::light_hold {

/// The timeouts the picker offers besides Never, in seconds, ascending.
inline constexpr int kIdleTimeoutChoicesSec[] = {60, 300, 600, 1800};

/// What the firmware reports, as the picker shows it. While the light hold has the
/// firmware's timer suspended, `enabled` reads false because of the hold, so the shown
/// setting keeps what was reported before the suspend.
class IdleTimerReading {
  public:
    /// Applies one status frame; each field is absent when the frame left it alone.
    void on_status(std::optional<bool> enabled, std::optional<double> timeout_sec);

    /// The hold suspended (true) or gave back (false) the firmware's timer.
    void set_suspended(bool suspended) {
        suspended_ = suspended;
    }

    /// The user picked @p seconds (0 = Never) while the timer is suspended: the firmware
    /// cannot confirm it until the timer comes back, so the shown setting follows the pick.
    void note_pick_while_suspended(int seconds);

    /// Forget everything: the printer changed.
    void clear() {
        *this = IdleTimerReading{};
    }

    /// Both fields have been reported with the timer live at least once.
    [[nodiscard]] bool known() const {
        return shown_enabled_.has_value() && timeout_sec_.has_value();
    }
    /// The user's setting: false is Never.
    [[nodiscard]] bool shown_enabled() const {
        return shown_enabled_.value_or(false);
    }
    /// The user's setting is known to be Never.
    [[nodiscard]] bool user_disabled() const {
        return shown_enabled_.has_value() && !*shown_enabled_;
    }
    [[nodiscard]] bool firmware_enabled() const {
        return firmware_enabled_;
    }
    [[nodiscard]] bool suspended() const {
        return suspended_;
    }
    [[nodiscard]] double timeout_sec() const {
        return timeout_sec_.value_or(0.0);
    }

  private:
    std::optional<bool> shown_enabled_;
    std::optional<double> timeout_sec_;
    bool firmware_enabled_ = false;
    bool suspended_ = false;
};

/// The rows of the dropdown and the one the firmware's setting selects.
struct IdlePicker {
    /// Seconds per row: 0 (Never) first, then the offered timeouts ascending, with the
    /// firmware's own timeout among them when it is not an offered one.
    std::vector<int> seconds;
    int selected = 0;
};

[[nodiscard]] IdlePicker build_picker(const IdleTimerReading& reading);

/// The G-code, one command per entry, that makes the firmware's timer follow a pick of
/// @p seconds (0 = Never). A timer the hold has suspended stays suspended: the enable
/// command would end the suspend, so it is not sent then.
[[nodiscard]] std::vector<std::string> pick_gcodes(const IdleTimer& timer, int seconds,
                                                   const IdleTimerReading& reading);

} // namespace helix::light_hold
