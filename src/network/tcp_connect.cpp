// SPDX-License-Identifier: GPL-3.0-or-later

#include "tcp_connect.h"

#include <cerrno>
#include <fcntl.h>
#include <sys/poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

namespace helix {

/// The firmware has select() linked already and poll() only as a wrapper around it; the
/// desktop keeps poll(), which has no FD_SETSIZE ceiling.
bool wait_fd(int fd, bool for_write, int timeout_ms) {
#if defined(ESP_PLATFORM)
    fd_set set;
    FD_ZERO(&set);
    FD_SET(fd, &set);
    timeval tv{timeout_ms / 1000, (timeout_ms % 1000) * 1000};
    return ::select(fd + 1, for_write ? nullptr : &set, for_write ? &set : nullptr, nullptr, &tv) ==
           1;
#else
    pollfd pfd{fd, static_cast<short>(for_write ? POLLOUT : POLLIN), 0};
    return ::poll(&pfd, 1, timeout_ms) == 1;
#endif
}

TcpConnect tcp_connect(const sockaddr_in& addr, std::chrono::milliseconds timeout) {
    TcpConnect out;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return out;
    }
    const int flags = ::fcntl(fd, F_GETFL, 0);
    bool connected = false;
    if (flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0) {
        if (::connect(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0) {
            connected = true;
        } else if (errno != EINPROGRESS) {
            out.failure = classify_connect_failure(errno, 0);
        } else if (!wait_fd(fd, true, static_cast<int>(timeout.count()))) {
            out.failure = ConnectFailureKind::Timeout;
        } else {
            int err = 0;
            socklen_t len = sizeof(err);
            connected = ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) == 0 && err == 0;
            if (!connected) {
                out.failure = classify_connect_failure(err, 0);
            }
        }
    }
    if (connected) {
        out.fd = fd;
    } else {
        ::close(fd);
    }
    return out;
}

} // namespace helix
