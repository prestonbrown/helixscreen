// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

// Not every platform has MSG_NOSIGNAL; the responder needs it so a client hangup
// fails send() instead of killing the test process with SIGPIPE.
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace helix::test {

/// Answers one connection with @p raw, a whole HTTP response as bytes, then
/// closes it, or with hold_open keeps it open and silent until destroyed.
/// With every_connection it answers each connection the same way until destroyed.
/// Given a list of replies, it answers the Nth connection with the Nth, then the last.
class ScriptedResponder {
  public:
    ScriptedResponder(std::string raw, bool hold_open, bool every_connection = false)
        : ScriptedResponder(std::vector<std::string>{std::move(raw)}, hold_open, every_connection) {
    }
    explicit ScriptedResponder(std::vector<std::string> replies)
        : ScriptedResponder(std::move(replies), false, true) {}
    ScriptedResponder(std::vector<std::string> replies, bool hold_open, bool every_connection)
        : replies_(std::move(replies)), hold_(hold_open), repeat_(every_connection) {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        REQUIRE(::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(::listen(listen_fd_, 4) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        port_ = ntohs(addr.sin_port);
        thread_ = std::thread([this] {
            while (serve() && repeat_) {
            }
        });
    }
    ~ScriptedResponder() {
        ::shutdown(listen_fd_, SHUT_RDWR);
        ::close(listen_fd_);
        const int conn = conn_.exchange(-1);
        if (conn >= 0) {
            ::shutdown(conn, SHUT_RDWR);
        }
        thread_.join();
    }
    [[nodiscard]] std::string base_url() const {
        return "http://127.0.0.1:" + std::to_string(port_);
    }

  private:
    /// One connection; false once the listener is closed.
    bool serve() {
        const int conn = ::accept(listen_fd_, nullptr, nullptr);
        if (conn < 0) {
            return false;
        }
        char buf[2048];
        std::string request;
        while (request.find("\r\n\r\n") == std::string::npos) {
            const ssize_t n = ::recv(conn, buf, sizeof(buf), 0);
            if (n <= 0) {
                break;
            }
            request.append(buf, static_cast<size_t>(n));
        }
        const std::string& raw = replies_[std::min(served_++, replies_.size() - 1)];
        ::send(conn, raw.data(), raw.size(), MSG_NOSIGNAL);
        if (hold_) {
            conn_ = conn;
            // Silent until the destructor shuts the socket down.
            while (::recv(conn, buf, sizeof(buf), 0) > 0) {
            }
        }
        ::close(conn);
        return true;
    }

    std::vector<std::string> replies_;
    size_t served_ = 0;
    bool hold_;
    bool repeat_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<int> conn_{-1};
    std::thread thread_;
};

} // namespace helix::test
