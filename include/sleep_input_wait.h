// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "display_backend.h"
#include "lvgl.h"

#include <cstdint>
#include <vector>

namespace helix {

/**
 * @brief Waits on input and queued work instead of polling
 *
 * Every input device has a 33 ms LVGL read timer, which wakes the main loop about 30 times
 * a second. begin() takes over the devices whose events arrive on a known fd, and wait()
 * sleeps on those fds and the main-loop wake fd (main_loop_wake.h) until one turns readable
 * or the timeout passes. A device that turned readable is read at once. Devices without a
 * known fd keep their timers.
 *
 * Asleep, the read timers stay paused, so a wake touch reaches the sleep controller as soon
 * as the kernel delivers it. Awake (watch_awake()), a pointer's timer is paused while
 * nothing touches it. Under a finger it runs, because long presses and a finger that stops
 * before it lifts are seen by reads that find nothing new. A keypad's always runs, because
 * held arrows repeat on it. Arrival reads come on top, at most one per gap, and leave a lift
 * for the timer to report.
 */
class SleepInputWait {
  public:
    /// Pauses the read timer of each source that is still an LVGL input device and whose
    /// timer is running. Calling it again first ends the previous wait.
    void begin(const std::vector<InputWakeSource>& sources);

    /// Keeps an awake wait on @p sources: starts it, and starts it over when a device came,
    /// went, or was enabled or disabled since the last call. @p min_gap_ms is the shortest
    /// time between two arrival reads of one device: one frame, since more are never drawn.
    void watch_awake(const std::vector<InputWakeSource>& sources, uint32_t min_gap_ms);

    /// Resumes the timers begin() paused, for the devices LVGL still has.
    void end();

    [[nodiscard]] bool active() const {
        return m_active;
    }

    /// Sleeps up to @p timeout_ms, returning early when a waited device or the main-loop
    /// wake fd turns readable. Reads each device that did. A device whose fd is
    /// closed or failed stops being waited on and gets its read timer back. Returns true
    /// when woken before the timeout.
    bool wait(uint32_t timeout_ms);

    /// Reads what has already arrived, however recent the last read. Never sleeps.
    void read_arrived();

  private:
    struct Device {
        InputWakeSource source;
        uint32_t last_read_ms = 0;
    };

    void take(const std::vector<InputWakeSource>& sources);
    /// Drops the devices that can no longer be waited on, giving a live one its timer back.
    void drop_unusable();
    bool poll_and_read(uint32_t timeout_ms, uint32_t min_gap_ms);

    std::vector<Device> m_devices;
    /// The enabled sources watch_awake() last took, whether or not each is still waited on.
    std::vector<InputWakeSource> m_watched;
    uint32_t m_min_gap_ms = 0;
    bool m_active = false;
    bool m_awake = false;
};

/// True when @p indev is one of LVGL's input devices right now.
bool indev_is_live(const lv_indev_t* indev);

/// False when lv_indev_enable() turned @p indev off, so LVGL does not read it.
bool indev_is_enabled(const lv_indev_t* indev);

} // namespace helix
