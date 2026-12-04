// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/timer_guard.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace helix::input {

/**
 * @brief Reads the volume keys straight from their evdev nodes (Linux)
 *
 * A volume rocker is a key device LVGL has no use for: it is not a keyboard, and
 * lv_evdev folds the kernel's auto-repeat into one long press. This reader opens
 * each node non-blocking, drains it from an lv_timer on the main thread, and hands
 * every press and auto-repeat to the step callback (+1 up, -1 down). Nothing
 * grabs the device, so other readers still see the keys. A node whose read fails
 * (unplugged) is closed and dropped.
 *
 * Main thread only.
 */
class VolumeKeyReader {
  public:
    using StepFn = std::function<void(int direction)>;

    static constexpr uint32_t kPollMs = 20;

    explicit VolumeKeyReader(StepFn on_step);
    ~VolumeKeyReader();

    VolumeKeyReader(const VolumeKeyReader&) = delete;
    VolumeKeyReader& operator=(const VolumeKeyReader&) = delete;

    /// Opens @p path read-only and non-blocking and starts reading it. False
    /// when it cannot be opened.
    bool open_device(const std::string& path);

    /// Reads @p fd from now on and closes it when done. The fd must be
    /// non-blocking and deliver struct input_event records.
    void add_fd(int fd);

    [[nodiscard]] size_t device_count() const {
        return fds_.size();
    }

    /// Reads everything the devices have ready and steps once per press and
    /// repeat in it. The reader's timer calls it every kPollMs.
    void poll();

  private:
    void close_all();

    StepFn on_step_;
    std::vector<int> fds_;
    helix::ui::LvglTimerGuard timer_;
};

} // namespace helix::input
