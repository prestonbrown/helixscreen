// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "json_fwd.h"

#include <atomic>
#include <cstdint>
#include <functional>

namespace helix::remote {

/// One scripted drag: press at (x, y), move by (dx, dy) at constant speed over `ms`, lift.
/// Coordinates are logical, as the user sees the screen.
struct FlickScript {
    int32_t x = 0;
    int32_t y = 0;
    int32_t dx = 0;
    int32_t dy = 0;
    int32_t ms = 200;
    int32_t hz = 100;     ///< touch reports a second
    int32_t hold_ms = 0;  ///< time the finger rests before it lifts
    int32_t press_ms = 0; ///< time the finger rests before it moves
};

/**
 * @brief Measures how evenly the screen moves and how late touch reaches LVGL
 *
 * start() records every drawn frame, the scroll offset it drew and the main thread's CPU
 * and wakeups until stop(), which returns the report. flick() plays a scripted finger
 * through a pointer device fed by a pipe, so its events arrive on an fd at their own times,
 * as a touch panel's do, whatever the app is busy with. Each event carries the time it was
 * written, and the device's reads are timed against it.
 *
 * Developer tool behind `ctl motion`; built only with the remote-control server.
 */
class MotionProbe {
  public:
    static MotionProbe& instance();

    /// UI thread. Starts over if already recording.
    void start();

    /// UI thread. Ends the recording and reports it.
    nlohmann::json stop();

    /// UI thread. Creates the pointer device if there is none. False without a display.
    bool ensure_pointer();

    /// Any thread but the UI one: blocks while the script plays. ensure_pointer() first.
    /// @param keep_going polled between events; false lifts the finger and returns
    void flick(const FlickScript& script, const std::function<bool()>& keep_going);

  private:
    MotionProbe() = default;
    std::atomic<int> write_fd_{-1};
};

} // namespace helix::remote
