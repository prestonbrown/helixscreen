// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#if defined(__linux__)

#include <spdlog/spdlog.h>

#include <cstring>
#include <linux/fb.h>
#include <sys/ioctl.h>

namespace helix::fbdev {

/// Unblank the framebuffer open at @p fd and reset its pan to (0,0). A step
/// the device does not support is logged and the other still runs. The caller
/// keeps @p fd: nothing here closes it.
inline void unblank(int fd) {
    if (ioctl(fd, FBIOBLANK, FB_BLANK_UNBLANK) != 0) {
        spdlog::warn("[Fbdev Backend] FBIOBLANK unblank failed: {}", strerror(errno));
    } else {
        spdlog::debug("[Fbdev Backend] Display unblanked via FBIOBLANK");
    }

    // The pan reset puts drawing back on the visible part of the framebuffer.
    struct fb_var_screeninfo var_info;
    if (ioctl(fd, FBIOGET_VSCREENINFO, &var_info) != 0) {
        spdlog::warn("[Fbdev Backend] FBIOGET_VSCREENINFO failed: {}", strerror(errno));
        return;
    }
    var_info.yoffset = 0;
    if (ioctl(fd, FBIOPAN_DISPLAY, &var_info) != 0) {
        spdlog::debug("[Fbdev Backend] FBIOPAN_DISPLAY failed: {} (may be unsupported)",
                      strerror(errno));
    } else {
        spdlog::debug("[Fbdev Backend] Display pan reset to yoffset=0");
    }
}

} // namespace helix::fbdev

#endif // __linux__
