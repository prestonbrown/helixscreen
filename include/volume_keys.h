// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "input_device_scanner.h"

#include <algorithm>

namespace helix::volume_keys {

/// Percent of volume one press of a volume key moves.
inline constexpr int kStepPercent = 5;

/// The evdev event type for keys (EV_KEY in linux/input-event-codes.h).
inline constexpr int kEvKey = 1;

/// The step one evdev event asks for: +1 for KEY_VOLUMEUP, -1 for KEY_VOLUMEDOWN,
/// 0 for anything else. A press (value 1) and the kernel's auto-repeat while the
/// key is held (value 2) both step; the release (value 0) does not.
inline int direction_for_event(int type, int code, int value) {
    if (type != kEvKey || (value != 1 && value != 2)) {
        return 0;
    }
    if (code == input::kKeyVolumeUp) {
        return 1;
    }
    if (code == input::kKeyVolumeDown) {
        return -1;
    }
    return 0;
}

/// The volume one step in @p direction moves @p current to, on the kStepPercent
/// grid: a level off the grid (set by the slider) goes to the next grid point that
/// way, so 82 steps up to 85 and down to 80. Clamped to 0..100; direction 0 keeps
/// @p current.
inline int stepped_volume(int current, int direction) {
    current = std::clamp(current, 0, 100);
    int next = current;
    if (direction > 0) {
        next = (current / kStepPercent + 1) * kStepPercent;
    } else if (direction < 0) {
        next = ((current + kStepPercent - 1) / kStepPercent - 1) * kStepPercent;
    }
    return std::clamp(next, 0, 100);
}

} // namespace helix::volume_keys
