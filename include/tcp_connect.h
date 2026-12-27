// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "utils/network_validation.h"

#include <chrono>
#include <netinet/in.h>
#include <sys/socket.h> // sockaddr_in on ESP-IDF

/**
 * @file tcp_connect.h
 * @brief A bounded, unprivileged IPv4 TCP connect
 */
namespace helix {

/// What an IPv4 TCP connect came to.
struct TcpConnect {
    int fd = -1; ///< Connected non-blocking socket the caller closes, or -1
    /// Why there is no socket: Refused means the host answered.
    ConnectFailureKind failure = ConnectFailureKind::Unknown;
};

/// Connects to @p addr, waiting at most @p timeout. Blocking.
TcpConnect tcp_connect(const sockaddr_in& addr, std::chrono::milliseconds timeout);

/// Waits for @p fd to be writable (@p for_write) or readable; false on timeout.
bool wait_fd(int fd, bool for_write, int timeout_ms);

} // namespace helix
