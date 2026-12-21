// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <arpa/inet.h>
#include <atomic>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "catch_amalgamated.hpp"

namespace helix_test {

/// A loopback HTTP listener that counts every request served and always
/// answers 200 with the JSON body it was built with — the bundle worker's
/// {"share_code": ...} shape or the crash worker's {"issue_number": ...}
/// shape. "Did anything leave the process" is then a request count.
class CountingWorkerStub {
  public:
    explicit CountingWorkerStub(std::string json_body) : body_(std::move(json_body)) {
        listen_fd_ = socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(listen_fd_ >= 0);

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = inet_addr("127.0.0.1");
        addr.sin_port = 0; // kernel picks a free port
        REQUIRE(bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        REQUIRE(listen(listen_fd_, 4) == 0);

        sockaddr_in bound{};
        socklen_t len = sizeof(bound);
        REQUIRE(getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&bound), &len) == 0);
        url_ = "http://127.0.0.1:" + std::to_string(ntohs(bound.sin_port)) + "/";

        thread_ = std::thread([this] { serve(); });
    }

    ~CountingWorkerStub() {
        stop();
    }

    const std::string& url() const {
        return url_;
    }

    int request_count() const {
        return count_.load();
    }

    void stop() {
        if (stopped_.exchange(true)) {
            return;
        }
        if (thread_.joinable()) {
            thread_.join();
        }
        if (listen_fd_ >= 0) {
            close(listen_fd_);
            listen_fd_ = -1;
        }
    }

  private:
    void serve() {
        while (!stopped_) {
            // Wait for a connection with a bounded poll so the loop re-checks
            // stopped_. SO_RCVTIMEO cannot do this: macOS accept() ignores it
            // and would block until a client connected, hanging stop().
            pollfd pfd{listen_fd_, POLLIN, 0};
            if (poll(&pfd, 1, 50) <= 0) {
                continue;
            }
            int fd = accept(listen_fd_, nullptr, nullptr);
            if (fd < 0) {
                continue; // spurious wakeup
            }

            // Accepted sockets do not inherit SO_RCVTIMEO on Linux; without
            // this a keep-alive client that sent its request would leave recv
            // blocked forever waiting for bytes that are never coming.
            struct timeval tv {};
            tv.tv_sec = 0;
            tv.tv_usec = 100 * 1000;
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            // Read the request head; the body is never parsed.
            std::string req;
            char buf[4096];
            while (req.find("\r\n\r\n") == std::string::npos && req.size() < (1U << 20)) {
                ssize_t n = recv(fd, buf, sizeof(buf), 0);
                if (n <= 0) {
                    break;
                }
                req.append(buf, static_cast<size_t>(n));
            }

            ++count_;

            const std::string http = "HTTP/1.1 200 OK\r\n"
                                     "Content-Type: application/json\r\n" +
                                     std::string("Content-Length: ") +
                                     std::to_string(body_.size()) +
                                     "\r\n"
                                     "Connection: close\r\n"
                                     "\r\n" +
                                     body_;
            send(fd, http.data(), http.size(), 0);
            close(fd);
        }
    }

    std::string body_;
    std::string url_;
    int listen_fd_ = -1;
    std::thread thread_;
    std::atomic<int> count_{0};
    std::atomic<bool> stopped_{false};
};

} // namespace helix_test
