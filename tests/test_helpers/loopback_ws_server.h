// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "hv/wsdef.h"
#include "loopback_http_server.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <arpa/inet.h>
#include <chrono>
#include <future>
#include <netinet/in.h>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

namespace helix::test {

/// A WebSocket server on a loopback port of its own that serves one connection: it
/// upgrades the client, reads its first frame, and answers the client's close.
///
/// Mode::Upgrade serves that one connection on a thread (up to 3 s for the accept,
/// 2 s per read). Mode::Silent listens and never accepts, so the kernel completes
/// the TCP handshake and nobody answers.
class LoopbackWsServer {
  public:
    enum class Mode { Upgrade, Silent };

    explicit LoopbackWsServer(Mode mode = Mode::Upgrade) : mode_(mode) {
        frame_future_ = frame_.get_future();
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t len = sizeof(addr);
        const bool listening =
            listen_fd_ >= 0 &&
            ::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 &&
            ::listen(listen_fd_, 4) == 0 &&
            ::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) == 0;
        if (!listening) {
            spdlog::error("[LoopbackWsServer] could not listen on loopback");
            frame_.set_value(std::nullopt);
            return;
        }
        port_ = ntohs(addr.sin_port);
        if (mode_ == Mode::Upgrade) {
            thread_ = std::thread([this] { serve_one(); });
        }
    }

    LoopbackWsServer(const LoopbackWsServer&) = delete;
    LoopbackWsServer& operator=(const LoopbackWsServer&) = delete;

    ~LoopbackWsServer() {
        if (thread_.joinable()) {
            thread_.join();
        }
        if (listen_fd_ >= 0) {
            ::close(listen_fd_);
        }
    }

    [[nodiscard]] int port() const {
        return port_;
    }

    /// A loopback port nothing listens on.
    static int closed_port() {
        return free_loopback_port();
    }

    /// The text frame the client sent, unmasked; nullopt when none arrived in time
    /// or the exchange failed (the failure is logged).
    std::optional<std::string> wait_for_text_frame(std::chrono::milliseconds timeout) {
        if (!frame_future_.valid() ||
            frame_future_.wait_for(timeout) != std::future_status::ready) {
            return std::nullopt;
        }
        return frame_future_.get();
    }

  private:
    static constexpr int kAcceptWaitMs = 3000;
    static constexpr int kReadWaitMs = 2000;
    static constexpr int kCloseWaitMs = 500;

    /// Waits up to @p wait_ms for @p count bytes, appending them to @p into.
    static bool read_exact(int fd, size_t count, int wait_ms, std::string& into) {
        while (count > 0) {
            pollfd pfd{fd, POLLIN, 0};
            if (::poll(&pfd, 1, wait_ms) <= 0) {
                return false;
            }
            char buf[512];
            const ssize_t n = ::recv(fd, buf, std::min(count, sizeof(buf)), 0);
            if (n <= 0) {
                return false;
            }
            into.append(buf, static_cast<size_t>(n));
            count -= static_cast<size_t>(n);
        }
        return true;
    }

    static bool read_head(int fd, std::string& head) {
        while (head.find("\r\n\r\n") == std::string::npos) {
            if (!read_exact(fd, 1, kReadWaitMs, head)) {
                return false;
            }
        }
        return true;
    }

    static std::string header_value(const std::string& head, const std::string& name) {
        const auto at = head.find(name + ": ");
        if (at == std::string::npos) {
            return {};
        }
        const auto start = at + name.size() + 2;
        return head.substr(start, head.find("\r\n", start) - start);
    }

    /// One masked text frame with a 7-bit or 16-bit length.
    static std::optional<std::string> read_text_frame(int fd) {
        std::string header;
        if (!read_exact(fd, 2, kReadWaitMs, header)) {
            return fail("no frame header");
        }
        const auto byte0 = static_cast<unsigned char>(header[0]);
        const auto byte1 = static_cast<unsigned char>(header[1]);
        if ((byte0 & 0x0F) != WS_OPCODE_TEXT || (byte0 & 0x80) == 0) {
            return fail("first frame is not a final text frame");
        }
        if ((byte1 & 0x80) == 0) {
            return fail("client frame is not masked");
        }
        size_t length = byte1 & 0x7F;
        if (length == 126) {
            std::string ext;
            if (!read_exact(fd, 2, kReadWaitMs, ext)) {
                return fail("no 16-bit length");
            }
            length = (static_cast<unsigned char>(ext[0]) << 8) | static_cast<unsigned char>(ext[1]);
        } else if (length > 126) {
            return fail("frame longer than this server reads");
        }
        std::string mask;
        std::string payload;
        if (!read_exact(fd, 4, kReadWaitMs, mask) ||
            !read_exact(fd, length, kReadWaitMs, payload)) {
            return fail("frame cut short");
        }
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<char>(payload[i] ^ mask[i % 4]);
        }
        return payload;
    }

    static std::optional<std::string> fail(const char* why) {
        spdlog::warn("[LoopbackWsServer] exchange failed: {}", why);
        return std::nullopt;
    }

    void serve_one() {
        pollfd pfd{listen_fd_, POLLIN, 0};
        if (::poll(&pfd, 1, kAcceptWaitMs) <= 0) {
            frame_.set_value(fail("no connection within 3 s"));
            return;
        }
        const int fd = ::accept(listen_fd_, nullptr, nullptr);
        if (fd < 0) {
            frame_.set_value(fail("accept failed"));
            return;
        }
        frame_.set_value(exchange(fd));
        ::close(fd);
    }

    /// Upgrades, reads the first frame, then answers the client's close.
    static std::optional<std::string> exchange(int fd) {
        std::string head;
        if (!read_head(fd, head)) {
            return fail("no HTTP head");
        }
        const std::string key = header_value(head, "Sec-WebSocket-Key");
        if (key.empty()) {
            return fail("upgrade request has no key");
        }
        char accept[64] = {0};
        ws_encode_key(key.c_str(), accept);
        const std::string response =
            std::string("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                        "Connection: Upgrade\r\nSec-WebSocket-Accept: ") +
            accept + "\r\n\r\n";
        if (::send(fd, response.data(), response.size(), MSG_NOSIGNAL) < 0) {
            return fail("could not answer the upgrade");
        }
        const auto text = read_text_frame(fd);

        // The client's close arrives next; answering it lets the client hang up.
        std::string closing;
        read_exact(fd, 6, kCloseWaitMs, closing);
        const char close_frame[2] = {static_cast<char>(0x88), 0};
        (void)::send(fd, close_frame, sizeof(close_frame), MSG_NOSIGNAL);
        return text;
    }

    Mode mode_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::thread thread_;
    std::promise<std::optional<std::string>> frame_;
    std::future<std::optional<std::string>> frame_future_;
};

} // namespace helix::test
