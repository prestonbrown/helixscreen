// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "vt_terminal.h"

#include <spdlog/spdlog.h>

#include <atomic>

#ifdef __linux__
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <linux/vt.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace helix {

namespace {

std::atomic<bool> s_release_pending{false};
std::atomic<bool> s_acquire_pending{false};
std::atomic<VtTerminal::WakeFn> s_wake{nullptr};
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<VtTerminal::WakeFn>::is_always_lock_free);

#ifdef __linux__
// SIGUSR1 is the screenshot trigger, so the VT signals come from the real-time range.
int release_signal() {
    return SIGRTMIN;
}
int acquire_signal() {
    return SIGRTMIN + 1;
}

// Read by the handler, which must not call into libc to learn the number.
std::atomic<int> s_release_signo{0};

void on_vt_signal(int sig) {
    if (sig == s_release_signo.load()) {
        s_release_pending.store(true);
    } else {
        s_acquire_pending.store(true);
    }
    if (VtTerminal::WakeFn wake = s_wake.load()) {
        wake();
    }
}
#endif

} // namespace

VtTerminal::~VtTerminal() {
#ifdef __linux__
    if (process_mode_) {
        restore_auto_mode();
    }
    if (fd_ >= 0) {
        close(fd_);
    }
#endif
}

VtTerminal::Pending VtTerminal::take_pending() {
    Pending p;
    p.release = s_release_pending.exchange(false);
    p.acquire = s_acquire_pending.exchange(false);
    return p;
}

#ifdef __linux__

bool VtTerminal::open() {
    if (fd_ >= 0) {
        return true;
    }
    // O_WRONLY: a service with SupplementaryGroups=tty has write access only.
    fd_ = ::open("/dev/tty0", O_WRONLY | O_CLOEXEC);
    if (fd_ < 0) {
        spdlog::info("[VtSwitch] No VT to switch from (/dev/tty0: {}); Ctrl+Alt+Fn stays off",
                     strerror(errno));
        return false;
    }
    vt_mode mode{};
    if (ioctl(fd_, VT_GETMODE, &mode) != 0) {
        spdlog::info("[VtSwitch] /dev/tty0 is not a VT ({}); Ctrl+Alt+Fn stays off",
                     strerror(errno));
        close(fd_);
        fd_ = -1;
        return false;
    }
    return true;
}

bool VtTerminal::enter_process_mode(WakeFn wake) {
    if (fd_ < 0) {
        return false;
    }
    s_wake.store(wake);
    s_release_signo.store(release_signal());

    struct sigaction sa {};
    sa.sa_handler = on_vt_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    sigaction(release_signal(), &sa, nullptr);
    sigaction(acquire_signal(), &sa, nullptr);

    vt_mode mode{};
    mode.mode = VT_PROCESS;
    mode.relsig = static_cast<short>(release_signal());
    mode.acqsig = static_cast<short>(acquire_signal());
    if (ioctl(fd_, VT_SETMODE, &mode) != 0) {
        spdlog::info("[VtSwitch] VT_SETMODE refused ({}); Ctrl+Alt+Fn stays off", strerror(errno));
        return false;
    }
    process_mode_ = true;
    spdlog::info("[VtSwitch] Ctrl+Alt+Fn hands the screen to the console and back");
    return true;
}

void VtTerminal::restore_auto_mode() {
    if (fd_ < 0 || !process_mode_) {
        return;
    }
    vt_mode mode{};
    mode.mode = VT_AUTO;
    if (ioctl(fd_, VT_SETMODE, &mode) != 0) {
        spdlog::warn("[VtSwitch] VT_SETMODE VT_AUTO failed: {}", strerror(errno));
    }
    process_mode_ = false;
    // The handlers stay installed: a signal already in flight must not take the
    // default action, which ends the process.
    s_wake.store(nullptr);
}

void VtTerminal::allow_release() {
    if (fd_ >= 0 && ioctl(fd_, VT_RELDISP, 1) != 0) {
        spdlog::warn("[VtSwitch] VT_RELDISP 1 failed: {}", strerror(errno));
    }
}

void VtTerminal::ack_acquire() {
    if (fd_ >= 0 && ioctl(fd_, VT_RELDISP, VT_ACKACQ) != 0) {
        spdlog::debug("[VtSwitch] VT_RELDISP VT_ACKACQ: {}", strerror(errno));
    }
}

#else // !__linux__

bool VtTerminal::open() {
    return false;
}
bool VtTerminal::enter_process_mode(WakeFn) {
    return false;
}
void VtTerminal::restore_auto_mode() {}
void VtTerminal::allow_release() {}
void VtTerminal::ack_acquire() {}

#endif

} // namespace helix
