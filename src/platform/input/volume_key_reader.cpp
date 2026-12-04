// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "volume_key_reader.h"

#if defined(__linux__) && !defined(__ANDROID__)

#include "volume_keys.h"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <linux/input.h>
#include <unistd.h>

namespace helix::input {

VolumeKeyReader::VolumeKeyReader(StepFn on_step) : on_step_(std::move(on_step)) {}

VolumeKeyReader::~VolumeKeyReader() {
    timer_.reset();
    close_all();
}

bool VolumeKeyReader::open_device(const std::string& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) {
        spdlog::warn("[VolumeKeys] Cannot open {}: {}", path, strerror(errno));
        return false;
    }
    add_fd(fd);
    spdlog::info("[VolumeKeys] Reading volume keys from {}", path);
    return true;
}

void VolumeKeyReader::add_fd(int fd) {
    fds_.push_back(fd);
    if (!timer_) {
        timer_.reset(lv_timer_create(
            [](lv_timer_t* t) { static_cast<VolumeKeyReader*>(lv_timer_get_user_data(t))->poll(); },
            kPollMs, this));
    }
}

void VolumeKeyReader::poll() {
    // Steps are collected first: the callback may run for a while (sound, HUD), and
    // the fd list must not change under the loop.
    std::vector<int> steps;
    for (auto it = fds_.begin(); it != fds_.end();) {
        bool keep = true;
        for (;;) {
            struct input_event events[16];
            const ssize_t n = ::read(*it, events, sizeof(events));
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                break;
            }
            if (n <= 0) {
                spdlog::warn("[VolumeKeys] Volume key device gone ({}); no longer reading it",
                             n == 0 ? "end of file" : strerror(errno));
                keep = false;
                break;
            }
            const size_t count = static_cast<size_t>(n) / sizeof(struct input_event);
            for (size_t i = 0; i < count; ++i) {
                const int direction = volume_keys::direction_for_event(
                    events[i].type, events[i].code, events[i].value);
                if (direction != 0) {
                    steps.push_back(direction);
                }
            }
        }
        if (keep) {
            ++it;
        } else {
            ::close(*it);
            it = fds_.erase(it);
        }
    }

    if (fds_.empty()) {
        timer_.reset();
    }
    for (int direction : steps) {
        on_step_(direction);
    }
}

void VolumeKeyReader::close_all() {
    for (int fd : fds_) {
        ::close(fd);
    }
    fds_.clear();
}

} // namespace helix::input

#else

// Elsewhere the keys come from the platform (SDL, Android): nothing is opened.
namespace helix::input {

VolumeKeyReader::VolumeKeyReader(StepFn on_step) : on_step_(std::move(on_step)) {}
VolumeKeyReader::~VolumeKeyReader() = default;

bool VolumeKeyReader::open_device(const std::string&) {
    return false;
}

void VolumeKeyReader::add_fd(int) {}

void VolumeKeyReader::poll() {}

} // namespace helix::input

#endif
