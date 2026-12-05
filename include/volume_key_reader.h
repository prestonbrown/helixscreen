// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "core/timer_guard.h"

#include <cstdint>
#include <functional>
#include <lvgl.h>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace helix::input {

/**
 * @brief Reads the volume keys straight from their evdev nodes (Linux)
 *
 * A volume rocker is a key device LVGL has no use for: it is not a keyboard, and
 * lv_evdev folds the kernel's auto-repeat into one long press. The reader is one
 * keypad input device for every volume node, whose read callback drains them and
 * hands each volume key event to the key callback; it reports nothing to LVGL. As
 * an input device it is read on LVGL's input period while awake. Its nodes sit in
 * one epoll set, so the ready callback can hand the backend a single fd that turns
 * readable when any node does, and while the display sleeps it is read only then.
 *
 * Nothing grabs a node, so other readers still see the keys. A node whose read
 * fails (unplugged) is closed at once; a rescan opens each node the scan names
 * that is not open yet (plugged in, or enumerated late). The input device lives
 * as long as LVGL does, and outlives the reader only as a device that reads nothing.
 *
 * Main thread only.
 */
class VolumeKeyReader {
  public:
    /// One volume key event: direction +1 up / -1 down, value 1 press, 2 repeat, 0 release.
    using KeyFn = std::function<void(int direction, int value)>;
    /// The event nodes that carry volume keys now.
    using ScanFn = std::function<std::vector<std::string>()>;
    /// The reader's input device exists: it and the fd that turns readable with any node.
    using ReadyFn = std::function<void(lv_indev_t* indev, int fd)>;

    static constexpr uint32_t kRescanMs = 2000;

    VolumeKeyReader(KeyFn on_key, ScanFn scan, ReadyFn on_ready = {});
    ~VolumeKeyReader();

    VolumeKeyReader(const VolumeKeyReader&) = delete;
    VolumeKeyReader& operator=(const VolumeKeyReader&) = delete;

    /// Opens what the scan names now, then rescans every kRescanMs.
    void start();

    /// Opens each node the scan names that is not open. The rescan timer calls it.
    void rescan();

    /// Reads @p fd, named @p path, from now on and closes it when done. The fd
    /// must be non-blocking and deliver struct input_event records. False when it
    /// cannot be watched (the fd is closed then).
    bool add_fd(int fd, const std::string& path);

    [[nodiscard]] size_t device_count() const {
        return devices_.size();
    }

    /// True when @p indev is a VolumeKeyReader's input device. It is a keypad, but
    /// not a keyboard: code that silences keyboards leaves it alone.
    static bool is_volume_keys(const lv_indev_t* indev);

  private:
    struct Device {
        std::string path;
        int fd = -1;
    };

    bool ensure_indev();
    static void read_cb(lv_indev_t* indev, lv_indev_data_t* data);
    void read_all();

    KeyFn on_key_;
    ScanFn scan_;
    ReadyFn on_ready_;
    std::vector<Device> devices_;
    std::set<std::string> unopenable_;
    int epoll_fd_ = -1;
    lv_indev_t* indev_ = nullptr;
    helix::ui::LvglTimerGuard rescan_timer_;
};

} // namespace helix::input
