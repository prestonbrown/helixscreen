// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// When the boot's first UI frame may replace the splash, free of ESP-IDF so the host
// suite tests it. C and C++: the presenter that asks is C.
//
// WiFi's start reads flash with the cache off (NVS, PHY calibration), and while the
// cache is off the panel refill cannot read the framebuffer, so it repeats stale
// lines. Over the static splash a repeat is mostly the same background; over the
// moment the home panel appears it is a visible glitch. So WiFi starts while the
// splash is up and the first frame waits for its start to return, but never longer
// than BOOT_FIRST_PRESENT_MAX_HOLD_US after that frame is ready, so a radio that
// hangs cannot keep the splash up.

#include <stdbool.h>
#include <stdint.h>

#define BOOT_FIRST_PRESENT_MAX_HOLD_US (1000 * 1000)

/// True once a first frame ready since @p ready_us may be shown: the network's start
/// has returned (@p net_started), or the frame has waited @p max_hold_us.
static inline bool boot_first_present_may_start(bool net_started, int64_t ready_us, int64_t now_us,
                                                int64_t max_hold_us) {
    return net_started || now_us - ready_us >= max_hold_us;
}
