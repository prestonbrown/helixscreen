// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// When the boot's WiFi bring-up may start, free of ESP-IDF so the host suite tests it.
//
// WiFi's start reads flash with the cache off (NVS, PHY calibration), and while the
// cache is off the panel refill cannot read the framebuffer, so the lines it was due
// to send repeat stale ones. Over the boot splash that shows as a tear. The bring-up
// therefore waits until the first full UI frame is on the panel, or until
// kBootNetMaxDeferUs has passed, so a display that never presents cannot keep the
// network down.

#include <cstdint>

inline constexpr int64_t kBootNetMaxDeferUs = 3 * 1000 * 1000;

/// True once the bring-up armed at @p armed_us may start: the first frame is up
/// (@p frame_presented), or the wait has run its course.
inline bool boot_net_may_start(bool frame_presented, int64_t armed_us, int64_t now_us,
                               int64_t max_defer_us = kBootNetMaxDeferUs) {
    return frame_presented || now_us - armed_us >= max_defer_us;
}
