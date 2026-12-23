// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sleep_input_wait.h"

#include "lvgl/src/indev/lv_indev_private.h"
#include "main_loop_wake.h"
#include "refresh_timing.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <iterator>
#include <poll.h>
#include <utility>
#ifdef __linux__
#include <linux/input.h>
#include <sys/ioctl.h>
#endif

namespace helix {

bool indev_is_live(const lv_indev_t* indev) {
    for (lv_indev_t* i = lv_indev_get_next(nullptr); i; i = lv_indev_get_next(i)) {
        if (i == indev) {
            return true;
        }
    }
    return false;
}

bool indev_is_enabled(const lv_indev_t* indev) {
    // LVGL has a setter (lv_indev_enable) and no getter.
    return indev->enabled != 0;
}

namespace {

void set_timer_paused(lv_indev_t* indev, bool paused) {
    lv_timer_t* timer = lv_indev_get_read_timer(indev);
    if (timer == nullptr || lv_timer_get_paused(timer) == paused) {
        return;
    }
    paused ? lv_timer_pause(timer) : lv_timer_resume(timer);
}

/// Whether a finger or key is down on @p s. LVGL's own state is not enough: a read wrapper
/// can report a held arrow or a bouncing press as released and still count on being read.
bool is_held(const InputWakeSource& s) {
    if (lv_indev_get_state(s.indev) == LV_INDEV_STATE_PRESSED) {
        return true;
    }
#ifdef __linux__
    // Every key and button the device has down, BTN_TOUCH included.
    std::array<uint8_t, KEY_MAX / 8 + 1> down{};
    if (ioctl(s.fd, EVIOCGKEY(down.size()), down.data()) > 0) {
        return std::any_of(down.begin(), down.end(), [](uint8_t b) { return b != 0; });
    }
#endif
    return false;
}

/// Reads @p indev. A lift is left for the read timer when @p hold_lift: a finger can bounce
/// as it leaves the glass, and a read between the bounces would report a second tap.
void read_device(lv_indev_t* indev, bool hold_lift) {
    indev->hold_release = hold_lift && lv_indev_get_type(indev) == LV_INDEV_TYPE_POINTER ? 1 : 0;
    lv_indev_read(indev);
    if (indev_is_live(indev)) {
        indev->hold_release = 0;
    }
}

} // namespace

void SleepInputWait::take(const std::vector<InputWakeSource>& sources) {
    end();
    for (const InputWakeSource& s : sources) {
        if (s.fd < 0 || !indev_is_live(s.indev)) {
            continue;
        }
        lv_timer_t* timer = lv_indev_get_read_timer(s.indev);
        if (!timer || lv_timer_get_paused(timer)) {
            continue;
        }
        lv_timer_pause(timer);
        // Old enough that the first event is read at once.
        m_devices.push_back({s, lv_tick_get() - kSleepingPeriodMs});
    }
    m_active = true;
}

void SleepInputWait::begin(const std::vector<InputWakeSource>& sources) {
    take(sources);
    m_awake = false;
    m_min_gap_ms = 0;
}

void SleepInputWait::watch_awake(const std::vector<InputWakeSource>& sources, uint32_t min_gap_ms) {
    std::vector<InputWakeSource> usable;
    std::copy_if(sources.begin(), sources.end(), std::back_inserter(usable),
                 [](const InputWakeSource& s) {
                     return indev_is_live(s.indev) && indev_is_enabled(s.indev);
                 });
    const auto same = [](const InputWakeSource& a, const InputWakeSource& b) {
        return a.indev == b.indev && a.fd == b.fd;
    };
    if (m_active && m_awake &&
        std::equal(usable.begin(), usable.end(), m_watched.begin(), m_watched.end(), same)) {
        return;
    }
    take(usable);
    for (const Device& d : m_devices) {
        d.source.indev->arrival_reads = 1;
    }
    m_watched = std::move(usable);
    m_awake = true;
    m_min_gap_ms = min_gap_ms;
}

void SleepInputWait::end() {
    for (const Device& d : m_devices) {
        if (indev_is_live(d.source.indev)) {
            set_timer_paused(d.source.indev, false);
            d.source.indev->arrival_reads = 0;
        }
    }
    m_devices.clear();
    m_active = false;
}

void SleepInputWait::drop_unusable() {
    // A device LVGL deleted has closed its fd, which a later open may reuse. A disabled
    // device is never read, so input pending on its fd would answer every wait at once;
    // it goes back to its read timer, which reads it again once it is enabled.
    m_devices.erase(std::remove_if(m_devices.begin(), m_devices.end(),
                                   [](const Device& d) {
                                       if (!indev_is_live(d.source.indev)) {
                                           return true;
                                       }
                                       if (!indev_is_enabled(d.source.indev)) {
                                           set_timer_paused(d.source.indev, false);
                                           d.source.indev->arrival_reads = 0;
                                           return true;
                                       }
                                       return false;
                                   }),
                    m_devices.end());
}

bool SleepInputWait::wait(uint32_t timeout_ms) {
    drop_unusable();
    if (m_awake) {
        for (const Device& d : m_devices) {
            set_timer_paused(d.source.indev, !is_held(d.source));
        }
    }
    return poll_and_read(timeout_ms, m_min_gap_ms);
}

void SleepInputWait::read_arrived() {
    drop_unusable();
    if (!m_devices.empty()) {
        poll_and_read(0, 0);
    }
}

bool SleepInputWait::poll_and_read(uint32_t timeout_ms, uint32_t min_gap_ms) {
    std::vector<pollfd> fds;
    fds.reserve(m_devices.size() + 1);
    for (const Device& d : m_devices) {
        const uint32_t since = lv_tick_elaps(d.last_read_ms);
        const bool rested = since >= min_gap_ms;
        // poll() skips a negative fd; the wait ends when this device may be read again.
        fds.push_back({rested ? d.source.fd : -1, POLLIN, 0});
        if (!rested) {
            timeout_ms = std::min(timeout_ms, min_gap_ms - since);
        }
    }
    const int loop_fd = main_loop_wake::fd();
    if (loop_fd >= 0) {
        fds.push_back({loop_fd, POLLIN, 0});
    }

    int n = poll(fds.data(), fds.size(), static_cast<int>(timeout_ms));
    if (n < 0 && errno == EINTR) {
        n = 0;
    }
    if (n <= 0) {
        return false;
    }
    // A source whose fd is closed or failed would answer every poll at once, so it is
    // dropped and its device handed back to its read timer, which sees the failure.
    std::vector<lv_indev_t*> readable;
    std::vector<Device> kept;
    kept.reserve(m_devices.size());
    for (size_t i = 0; i < m_devices.size(); ++i) {
        Device& d = m_devices[i];
        if ((fds[i].revents & (POLLNVAL | POLLERR | POLLHUP)) != 0) {
            set_timer_paused(d.source.indev, false);
            d.source.indev->arrival_reads = 0;
            continue;
        }
        if (fds[i].revents != 0) {
            readable.push_back(d.source.indev);
            d.last_read_ms = lv_tick_get();
        }
        kept.push_back(d);
    }
    m_devices = std::move(kept);
    const bool hold_lift = m_awake;
    // A read can wake the display, whose callback ends this wait and resumes every timer.
    for (lv_indev_t* indev : readable) {
        if (!m_active) {
            break;
        }
        read_device(indev, hold_lift);
    }
    if (loop_fd >= 0 && fds.back().revents != 0) {
        main_loop_wake::drain();
    }
    return true;
}

} // namespace helix
