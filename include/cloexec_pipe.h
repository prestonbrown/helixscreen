// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

namespace helix {

/// Accepts a connection on @p listen_fd whose descriptor closes in any child the
/// app execs. Linux sets the flag atomically with accept4(); macOS has no
/// accept4(), so it sets it right after. Returns the descriptor, or -1 with errno.
inline int accept_cloexec(int listen_fd) {
#ifdef __linux__
    return ::accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
#else
    const int fd = ::accept(listen_fd, nullptr, nullptr);
    if (fd >= 0) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
#endif
}

/// socket() whose descriptor closes in any child the app execs, so a child never
/// holds a listener's port open. Atomic with SOCK_CLOEXEC, set right after on
/// macOS, which lacks it. Returns the descriptor, or -1 with errno.
inline int socket_cloexec(int domain, int type, int protocol) {
#ifdef SOCK_CLOEXEC
    return ::socket(domain, type | SOCK_CLOEXEC, protocol);
#else
    const int fd = ::socket(domain, type, protocol);
    if (fd >= 0) {
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    return fd;
#endif
}

/// A pipe whose ends close in any child the app execs. Linux sets the flag
/// atomically with pipe2(); macOS has no pipe2(), so it sets it right after.
inline bool open_cloexec_pipe(int fds[2]) {
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC) == 0;
#else
    if (pipe(fds) != 0) {
        return false;
    }
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
    return true;
#endif
}

} // namespace helix
