// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "hv/HttpServer.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace helix::test {

/// A loopback port nothing was listening on when asked. Another process may bind it
/// any time after this returns, so it suits only a "nobody answers here" address.
inline int free_loopback_port() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    const bool ok = fd >= 0 && ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
    if (fd >= 0)
        ::close(fd);
    return ok ? ntohs(addr.sin_port) : 0;
}

/// A libhv HTTP server on a loopback port of its own, for the life of the object.
/// Register routes on service() before start().
class LoopbackHttpServer {
  public:
    LoopbackHttpServer() = default;
    LoopbackHttpServer(const LoopbackHttpServer&) = delete;
    LoopbackHttpServer& operator=(const LoopbackHttpServer&) = delete;

    ~LoopbackHttpServer() {
        stop();
    }

    /// Stop serving and join the loop thread; a second call does nothing. A subclass
    /// whose handlers read its own members calls this from its destructor, since
    /// those members are destroyed before this base's destructor runs.
    void stop() {
        server_.stop();
    }

    hv::HttpService& service() {
        return service_;
    }

    /// Start serving. False if the listener could not be created.
    ///
    /// The kernel picks the port as it binds the listener, so no other process can
    /// take it between choosing and binding. listen() returns before start() does,
    /// so the first connect is queued even before the loop thread runs.
    bool start() {
        const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        const bool listening = fd >= 0 &&
                               ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
                               ::listen(fd, SOMAXCONN) == 0 &&
                               ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
        if (!listening) {
            if (fd >= 0)
                ::close(fd);
            return false;
        }
        port_ = ntohs(addr.sin_port);
        server_.registerHttpService(&service_);
        // Port -1 tells libhv not to open a listener of its own; it serves this one.
        // Port 0 would have it open a second listener on an ephemeral port.
        server_.port = -1;
        server_.listenfd[0] = fd;
        // One loop thread: every case sends one request at a time, and libhv's
        // HttpMessage caches its Date header in a process-wide buffer that two loop
        // threads write without a lock.
        server_.setThreadNum(1);
        started_ = server_.start() == 0;
        if (!started_) {
            ::close(fd);
            server_.listenfd[0] = -1;
        }
        return started_;
    }

    [[nodiscard]] bool started() const {
        return started_;
    }

    std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }

  private:
    int port_ = 0;
    hv::HttpService service_;
    hv::HttpServer server_;
    bool started_ = false;
};

} // namespace helix::test
