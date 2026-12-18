// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "volume_key_reader.h"

#include <spdlog/spdlog.h>

#include <algorithm>

#if defined(__linux__) && !defined(__ANDROID__)

#include "volume_keys.h"

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/epoll.h>
#include <unistd.h>

namespace helix::input {

VolumeKeyReader::VolumeKeyReader(KeyFn on_key, ScanFn scan, ReadyFn on_ready)
    : on_key_(std::move(on_key)), scan_(std::move(scan)), on_ready_(std::move(on_ready)) {}

VolumeKeyReader::~VolumeKeyReader() {
    rescan_timer_.reset();
    // lv_deinit() deletes the input device; until then it reads nothing.
    if (indev_ && lv_is_initialized()) {
        lv_indev_set_driver_data(indev_, nullptr);
    }
    for (const Device& device : devices_) {
        ::close(device.fd);
    }
    devices_.clear();
    if (epoll_fd_ >= 0) {
        ::close(epoll_fd_);
    }
}

void VolumeKeyReader::start() {
    // The input device exists before any node does, so it is a wake source from the
    // start and a node plugged in while the display sleeps joins a set already waited on.
    ensure_indev();
    rescan();
    if (!rescan_timer_) {
        rescan_timer_.reset(lv_timer_create(
            [](lv_timer_t* t) {
                static_cast<VolumeKeyReader*>(lv_timer_get_user_data(t))->rescan();
            },
            kRescanMs, this));
    }
}

void VolumeKeyReader::rescan() {
    if (!scan_) {
        return;
    }
    for (const std::string& path : scan_()) {
        const bool open = std::any_of(devices_.begin(), devices_.end(),
                                      [&path](const Device& d) { return d.path == path; });
        if (open) {
            continue;
        }
        const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
        if (fd < 0) {
            // Once per node: the rescan asks again every kRescanMs.
            if (unopenable_.insert(path).second) {
                spdlog::debug("[VolumeKeys] Cannot open {}: {}", path, strerror(errno));
            }
            continue;
        }
        if (add_fd(fd, path)) {
            spdlog::info("[VolumeKeys] Reading volume keys from {}", path);
        }
    }
}

bool VolumeKeyReader::ensure_indev() {
    if (indev_) {
        return true;
    }
    epoll_fd_ = ::epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd_ < 0) {
        spdlog::warn("[VolumeKeys] epoll_create1 failed: {}", strerror(errno));
        return false;
    }
    indev_ = lv_indev_create();
    if (!indev_) {
        ::close(epoll_fd_);
        epoll_fd_ = -1;
        return false;
    }
    // A keypad in no group: whatever it reported would reach no widget, and it
    // reports nothing. It exists to be read on LVGL's input period and, while
    // the display sleeps, when the epoll set turns readable.
    lv_indev_set_type(indev_, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_read_cb(indev_, &VolumeKeyReader::read_cb);
    lv_indev_set_driver_data(indev_, this);
    if (on_ready_) {
        on_ready_(indev_, epoll_fd_);
    }
    return true;
}

bool VolumeKeyReader::add_fd(int fd, const std::string& path) {
    if (!ensure_indev()) {
        ::close(fd);
        return false;
    }
    struct epoll_event ev = {};
    ev.events = EPOLLIN;
    ev.data.fd = fd;
    if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
        spdlog::warn("[VolumeKeys] Cannot watch {}: {}", path, strerror(errno));
        ::close(fd);
        return false;
    }
    devices_.push_back({path, fd});
    return true;
}

bool VolumeKeyReader::is_volume_keys(const lv_indev_t* indev) {
    return indev && lv_indev_get_read_cb(const_cast<lv_indev_t*>(indev)) == &read_cb;
}

void VolumeKeyReader::read_cb(lv_indev_t* indev, lv_indev_data_t* data) {
    data->state = LV_INDEV_STATE_RELEASED;
    data->key = 0;
    if (auto* reader = static_cast<VolumeKeyReader*>(lv_indev_get_driver_data(indev))) {
        reader->read_all();
    }
}

void VolumeKeyReader::read_all() {
    // Events are collected first: the key callback may run for a while (sound,
    // HUD), and nothing it does may run inside the read loop.
    std::vector<std::pair<int, int>> keys;
    for (auto it = devices_.begin(); it != devices_.end();) {
        bool gone = false;
        for (;;) {
            struct input_event events[16];
            const ssize_t n = ::read(it->fd, events, sizeof(events));
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                break;
            }
            if (n <= 0) {
                spdlog::info("[VolumeKeys] {} is gone ({}); no longer reading it", it->path,
                             n == 0 ? "end of file" : strerror(errno));
                gone = true;
                break;
            }
            const size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
            for (size_t i = 0; i < count; ++i) {
                const int direction =
                    volume_keys::direction_for_key(events[i].type, events[i].code);
                if (direction != 0) {
                    keys.emplace_back(direction, events[i].value);
                }
            }
        }
        if (gone) {
            // Out of the set first: a hung-up node would keep it readable.
            ::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, it->fd, nullptr);
            ::close(it->fd);
            it = devices_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& [direction, value] : keys) {
        on_key_(direction, value);
    }
}

} // namespace helix::input

#else

// Elsewhere the keys come from the platform (SDL, Android): nothing is opened.
namespace helix::input {

VolumeKeyReader::VolumeKeyReader(KeyFn on_key, ScanFn scan, ReadyFn on_ready)
    : on_key_(std::move(on_key)), scan_(std::move(scan)), on_ready_(std::move(on_ready)) {}
VolumeKeyReader::~VolumeKeyReader() = default;

void VolumeKeyReader::start() {}
void VolumeKeyReader::rescan() {}

bool VolumeKeyReader::add_fd(int, const std::string&) {
    return false;
}

bool VolumeKeyReader::is_volume_keys(const lv_indev_t*) {
    return false;
}

} // namespace helix::input

#endif
