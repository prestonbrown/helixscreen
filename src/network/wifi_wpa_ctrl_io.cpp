// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_wpa_ctrl_io.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#include <sys/socket.h>
#include <thread>

namespace helix::wifi {

namespace {

using Clock = std::chrono::steady_clock;

/// A busy non-blocking socket is retried once a second for this long, as wpa_ctrl does.
constexpr auto kSendRetryWindow = std::chrono::seconds(5);

bool is_unsolicited(const char* data, size_t len) {
    return (len > 0 && data[0] == '<') || (len > 6 && std::strncmp(data, "IFNAME=", 7) == 0);
}

} // namespace

int wpa_ctrl_fd_request(int fd, const char* cmd, size_t cmd_len, char* reply, size_t* reply_len,
                        int timeout_ms) {
    const auto send_started = Clock::now();
    while (::send(fd, cmd, cmd_len, 0) < 0) {
        const bool busy = errno == EAGAIN || errno == EBUSY || errno == EWOULDBLOCK;
        if (!busy || Clock::now() - send_started > kSendRetryWindow) {
            return kWpaCtrlNotSent;
        }
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }

    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();
        if (left < 0) {
            return -2;
        }
        pollfd pfd{fd, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, static_cast<int>(left));
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready < 0) {
            return -1;
        }
        if (ready == 0) {
            return -2;
        }
        const ssize_t got = ::recv(fd, reply, *reply_len, 0);
        if (got < 0) {
            return -1;
        }
        if (is_unsolicited(reply, static_cast<size_t>(got))) {
            continue;
        }
        *reply_len = static_cast<size_t>(got);
        return 0;
    }
}

int wpa_ctrl_fd_pending(int fd) {
    pollfd pfd{fd, POLLIN, 0};
    return ::poll(&pfd, 1, 0) > 0 ? 1 : 0;
}

int wpa_ctrl_fd_attach(int fd, bool attach, int timeout_ms) {
    char buf[10];
    size_t len = sizeof(buf);
    const int rc = wpa_ctrl_fd_request(fd, attach ? "ATTACH" : "DETACH", 6, buf, &len, timeout_ms);
    if (rc < 0) {
        return rc;
    }
    return (len == 3 && std::memcmp(buf, "OK\n", 3) == 0) ? 0 : -1;
}

} // namespace helix::wifi
