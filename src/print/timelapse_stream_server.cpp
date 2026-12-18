// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_stream_server.h"

#include "cloexec_pipe.h"
#include "helix_thread.h"
#include "http_listen_socket.h"
#include "random_bytes.h"
#include "timelapse_stream.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace helix::timelapse {

namespace {

constexpr size_t kTokenBytes = 16;
constexpr size_t kSendChunkBytes = 64 * 1024;

std::string random_token() {
    unsigned char raw[kTokenBytes];
    fill_random_bytes(raw, sizeof(raw));
    static constexpr char kHex[] = "0123456789abcdef";
    std::string token;
    token.reserve(kTokenBytes * 2);
    for (const unsigned char b : raw) {
        token.push_back(kHex[b >> 4]);
        token.push_back(kHex[b & 0xf]);
    }
    return token;
}

const char* status_line_for(LoopbackVerdict verdict) {
    switch (verdict) {
    case LoopbackVerdict::Serve:
        return "200 OK";
    case LoopbackVerdict::NotFound:
        return "404 Not Found";
    case LoopbackVerdict::Forbidden:
        return "403 Forbidden";
    case LoopbackVerdict::BadMethod:
        return "405 Method Not Allowed";
    case LoopbackVerdict::BadRequest:
        break;
    }
    return "400 Bad Request";
}

std::string empty_response(const char* status, const std::string& extra_headers = {}) {
    return fmt::format("HTTP/1.1 {}\r\nContent-Length: 0\r\n{}Connection: close\r\n\r\n", status,
                       extra_headers);
}

} // namespace

StreamLoopbackServer::StreamLoopbackServer(StreamedVideo& video, LoopbackLimits limits,
                                           std::string bind_ipv4)
    : video_(video), limits_(limits), bind_ipv4_(std::move(bind_ipv4)) {}

StreamLoopbackServer::~StreamLoopbackServer() {
    stop();
}

bool StreamLoopbackServer::start() {
    if (listen_fd_ >= 0) {
        return true;
    }
    if (!open_cloexec_pipe(stop_pipe_)) {
        return false;
    }
    listen_fd_ = bind_tcp_listener(bind_ipv4_.c_str(), 0, &port_);
    if (listen_fd_ < 0) {
        stop();
        return false;
    }
    // The decoder child inherits nothing of the server.
    ::fcntl(listen_fd_, F_SETFD, FD_CLOEXEC);
    token_ = random_token();
    touch();
    accept_thread_ = helix::make_thread([this] { accept_loop(); });
    spdlog::debug("[TimelapseStream] Serving {} on {}:{}", video_.name(), bind_ipv4_, port_);
    return true;
}

void StreamLoopbackServer::stop() {
    if (stop_pipe_[1] >= 0) {
        // Never read: the pipe stays readable, so every wait sees it.
        const char byte = 1;
        [[maybe_unused]] const ssize_t n = ::write(stop_pipe_[1], &byte, 1);
    }
    if (accept_thread_.joinable()) {
        accept_thread_.join();
    }
    {
        std::lock_guard<std::mutex> lock(conns_mutex_);
        for (auto& conn : conns_) {
            if (conn->thread.joinable()) {
                conn->thread.join();
            }
        }
        conns_.clear();
    }
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
    for (int& fd : stop_pipe_) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
}

std::string StreamLoopbackServer::url() const {
    return fmt::format("http://{}:{}/{}/video.mp4", bind_ipv4_, port_, token_);
}

bool StreamLoopbackServer::stop_requested() const {
    pollfd p{stop_pipe_[0], POLLIN, 0};
    return ::poll(&p, 1, 0) > 0;
}

bool StreamLoopbackServer::wait_fd(int fd, short events, int timeout_ms) const {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        pollfd fds[2] = {{fd, events, 0}, {stop_pipe_[0], POLLIN, 0}};
        int wait_ms = -1;
        if (timeout_ms >= 0) {
            const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            wait_ms = static_cast<int>(std::max<int64_t>(0, left.count()));
        }
        const int ready = ::poll(fds, 2, wait_ms);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready <= 0 || fds[1].revents != 0) {
            return false;
        }
        return (fds[0].revents & (events | POLLERR | POLLHUP)) != 0;
    }
}

bool StreamLoopbackServer::send_all(int fd, const char* data, size_t len) const {
    while (len > 0) {
        if (!wait_fd(fd, POLLOUT, -1)) {
            return false;
        }
        const ssize_t n = ::send(fd, data, len, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        if (n <= 0) {
            return false;
        }
        data += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

void StreamLoopbackServer::reap_locked() {
    for (auto it = conns_.begin(); it != conns_.end();) {
        if ((*it)->done.load()) {
            if ((*it)->thread.joinable()) {
                (*it)->thread.join();
            }
            it = conns_.erase(it);
        } else {
            ++it;
        }
    }
}

void StreamLoopbackServer::touch() {
    last_activity_ms_.store(std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

bool StreamLoopbackServer::idle_expired() {
    if (limits_.idle_timeout_ms <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(conns_mutex_);
    reap_locked();
    if (!conns_.empty()) {
        return false;
    }
    const int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
    return now - last_activity_ms_.load() >= limits_.idle_timeout_ms;
}

void StreamLoopbackServer::accept_loop() {
    // An idle timeout is checked at least this often.
    const int check_ms =
        limits_.idle_timeout_ms > 0 ? std::min(limits_.idle_timeout_ms, kIdleCheckMs) : -1;
    while (true) {
        if (!wait_fd(listen_fd_, POLLIN, check_ms)) {
            if (stop_requested()) {
                return;
            }
            if (idle_expired()) {
                spdlog::info("[TimelapseStream] {} sat idle for {} s; no longer served",
                             video_.name(), limits_.idle_timeout_ms / 1000);
                // stop() reads listen_fd_ only after joining this thread.
                ::close(listen_fd_);
                listen_fd_ = -1;
                expired_.store(true);
                return;
            }
            continue;
        }
        const int fd = helix::accept_cloexec(listen_fd_);
        if (fd < 0) {
            if (errno == EMFILE || errno == ENFILE || errno == ENOBUFS || errno == ENOMEM) {
                // The pending connection stays queued and the listener stays
                // readable: wait for descriptors to free, or for stop.
                pollfd stop_fd{stop_pipe_[0], POLLIN, 0};
                if (::poll(&stop_fd, 1, kAcceptBackoffMs) > 0) {
                    return;
                }
            }
            continue;
        }
        std::lock_guard<std::mutex> lock(conns_mutex_);
        reap_locked();
        if (static_cast<int>(conns_.size()) >= limits_.max_connections) {
            spdlog::debug("[TimelapseStream] Refusing a connection: {} already open",
                          limits_.max_connections);
            ::close(fd);
            continue;
        }
        touch();
        auto conn = std::make_unique<Connection>();
        conn->fd = fd;
        Connection* raw = conn.get();
        conns_.push_back(std::move(conn));
        raw->thread = helix::make_thread([this, raw] { serve(*raw); });
    }
}

void StreamLoopbackServer::serve(Connection& conn) {
    const int fd = conn.fd;
    struct Finish {
        StreamLoopbackServer& server;
        Connection& c;
        ~Finish() {
            ::close(c.fd);
            server.touch();
            c.done.store(true);
        }
    } finish{*this, conn};

    // The request head, within its deadline and size cap.
    std::string head;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(limits_.head_timeout_ms);
    char buf[1024];
    while (head.find("\r\n\r\n") == std::string::npos) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now());
        if (head.size() >= limits_.max_head_bytes || left.count() <= 0 ||
            !wait_fd(fd, POLLIN, static_cast<int>(left.count()))) {
            return;
        }
        const ssize_t n = ::recv(fd, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
            continue;
        }
        if (n <= 0) {
            return;
        }
        head.append(buf, static_cast<size_t>(n));
    }
    head.resize(head.find("\r\n\r\n") + 2);

    const LoopbackVerdict verdict = judge_loopback_request(head, token_, bind_ipv4_, port_);
    if (verdict != LoopbackVerdict::Serve) {
        spdlog::warn("[TimelapseStream] Refused a request on {}: {}", bind_ipv4_,
                     status_line_for(verdict));
        const std::string resp = empty_response(status_line_for(verdict));
        send_all(fd, resp.data(), resp.size());
        return;
    }

    const std::optional<uint64_t> size = video_.size();
    if (!size) {
        const std::string resp = empty_response("502 Bad Gateway");
        send_all(fd, resp.data(), resp.size());
        return;
    }
    uint64_t first = 0;
    uint64_t last = *size - 1;
    std::string status = "200 OK";
    std::string range_header;
    const std::string_view range_text = header_value(head, "Range");
    if (!range_text.empty()) {
        const auto range = parse_range_header(range_text, *size);
        if (!range) {
            const std::string resp = empty_response(
                "416 Range Not Satisfiable", fmt::format("Content-Range: bytes */{}\r\n", *size));
            send_all(fd, resp.data(), resp.size());
            return;
        }
        first = range->first;
        last = range->second;
        status = "206 Partial Content";
        range_header = fmt::format("Content-Range: bytes {}-{}/{}\r\n", first, last, *size);
    }
    const std::string resp_head =
        fmt::format("HTTP/1.1 {}\r\nContent-Type: video/mp4\r\nAccept-Ranges: bytes\r\n{}"
                    "Content-Length: {}\r\nConnection: close\r\n\r\n",
                    status, range_header, last - first + 1);
    if (!send_all(fd, resp_head.data(), resp_head.size()) || head.rfind("HEAD ", 0) == 0) {
        return;
    }

    std::vector<uint8_t> chunk(kSendChunkBytes);
    uint64_t pos = first;
    while (pos <= last) {
        const size_t want = static_cast<size_t>(std::min<uint64_t>(chunk.size(), last - pos + 1));
        const int64_t n = video_.read_at(pos, chunk.data(), want);
        if (n <= 0) {
            // The client sees a body shorter than its Content-Length: a failed read.
            return;
        }
        if (!send_all(fd, reinterpret_cast<const char*>(chunk.data()), static_cast<size_t>(n))) {
            return;
        }
        pos += static_cast<uint64_t>(n);
    }
}

// LanVideoShare

LanVideoShare::LanVideoShare(std::unique_ptr<IFileRangeReader> reader, std::string name,
                             const LoopbackLimits& limits, const std::string& lan_ipv4)
    : video_(std::make_unique<StreamedVideo>(std::move(reader), std::move(name))),
      server_(*video_, limits, lan_ipv4) {}

LanVideoShare::~LanVideoShare() {
    // A connection blocked on the printer returns at once, so stop() joins promptly.
    video_->cancel();
    server_.stop();
}

const std::string& LanVideoShare::filename() const {
    return video_->name();
}

std::unique_ptr<LanVideoShare> LanVideoShare::start(std::unique_ptr<IFileRangeReader> reader,
                                                    std::string name, const std::string& lan_ipv4,
                                                    LoopbackLimits limits) {
    if (!reader || lan_ipv4.empty()) {
        return nullptr;
    }
    std::unique_ptr<LanVideoShare> share(
        new LanVideoShare(std::move(reader), std::move(name), limits, lan_ipv4));
    if (!share->server_.start()) {
        spdlog::warn("[TimelapseStream] Could not serve {} on {}", share->filename(), lan_ipv4);
        return nullptr;
    }
    spdlog::info("[TimelapseStream] Sharing {} with phones on {}", share->filename(), lan_ipv4);
    return share;
}

} // namespace helix::timelapse
