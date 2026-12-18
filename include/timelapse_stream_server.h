// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Serves one StreamedVideo over HTTP by range. On 127.0.0.1 a decoder child
// (ffmpeg) reads it while the API key and the remote connection stay in this
// process; on the LAN address a phone reads it, since Moonraker refuses a
// phone it does not trust. The URL carries a random token and the server
// answers nothing else: judge_loopback_request() in timelapse_stream.h holds
// the rules.

#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace helix {
class IFileRangeReader;
}

namespace helix::timelapse {

class StreamedVideo;

/// What one loopback server allows. A client that stops reading (a paused
/// decoder) is never dropped for it: a body cut short reads as the video's
/// end. stop() ends every connection, and the connection cap bounds how many
/// a stalled client holds.
struct LoopbackLimits {
    /// Connections served at once; more are closed unanswered. A decoder that
    /// seeks opens its next connection before it closes the last.
    int max_connections = 4;
    /// A client has this long to send its request head.
    int head_timeout_ms = 5000;
    /// A request head still unfinished at this size is dropped.
    size_t max_head_bytes = 8192;
    /// With no connection open for this long the server stops listening for
    /// good, and its URL is dead. 0 keeps it listening until stop().
    int idle_timeout_ms = 0;
};

class StreamLoopbackServer {
  public:
    /// How long accept waits before it retries when the process is out of descriptors.
    static constexpr int kAcceptBackoffMs = 100;
    /// The longest an expired idle timeout goes unnoticed.
    static constexpr int kIdleCheckMs = 1000;

    /// Serves on @p bind_ipv4, which is also the only Host a request may name.
    explicit StreamLoopbackServer(StreamedVideo& video, LoopbackLimits limits = {},
                                  std::string bind_ipv4 = "127.0.0.1");
    /// stop().
    ~StreamLoopbackServer();
    StreamLoopbackServer(const StreamLoopbackServer&) = delete;
    StreamLoopbackServer& operator=(const StreamLoopbackServer&) = delete;

    /// Bind the address on a free port and start accepting. False when it cannot.
    bool start();
    /// Close every connection and join every thread. Idempotent.
    void stop();

    /// http://<address>:<port>/<token>/video.mp4
    [[nodiscard]] std::string url() const;

    /// True once the idle timeout has closed the listener.
    [[nodiscard]] bool expired() const {
        return expired_.load();
    }

  private:
    struct Connection {
        int fd = -1;
        std::thread thread;
        std::atomic<bool> done{false};
    };

    void accept_loop();
    /// No connection is open and none has been for the idle timeout.
    bool idle_expired();
    /// Notes that a client was just served or connected.
    void touch();
    void serve(Connection& conn);
    /// Joins and forgets connections that finished. Caller holds conns_mutex_.
    void reap_locked();
    /// True once stop() has been called.
    bool stop_requested() const;
    /// Waits for @p events on @p fd or the stop pipe; true when @p fd is ready.
    bool wait_fd(int fd, short events, int timeout_ms) const;
    bool send_all(int fd, const char* data, size_t len) const;

    StreamedVideo& video_;
    LoopbackLimits limits_;
    std::string bind_ipv4_;
    std::string token_;
    int port_ = 0;
    int listen_fd_ = -1;
    int stop_pipe_[2] = {-1, -1};
    std::thread accept_thread_;

    std::mutex conns_mutex_;
    std::list<std::unique_ptr<Connection>> conns_;
    std::atomic<int64_t> last_activity_ms_{0};
    std::atomic<bool> expired_{false};
};

/**
 * @brief One video offered to phones on the LAN, relayed from the printer
 *
 * The phone fetches from this process, which reads the printer with its own
 * credentials. The URL is a capability: anyone on the LAN holding it can read
 * this one file, by GET or HEAD, until the share sits idle for
 * kIdleTimeoutMs or is destroyed.
 */
class LanVideoShare {
  public:
    static constexpr int kIdleTimeoutMs = 10 * 60 * 1000;

    /// Serves @p reader's file as @p name on @p lan_ipv4; null when the
    /// address cannot be bound.
    static std::unique_ptr<LanVideoShare> start(std::unique_ptr<IFileRangeReader> reader,
                                                std::string name, const std::string& lan_ipv4,
                                                LoopbackLimits limits = default_limits());
    /// Stops the read in flight, then the server.
    ~LanVideoShare();
    LanVideoShare(const LanVideoShare&) = delete;
    LanVideoShare& operator=(const LanVideoShare&) = delete;

    [[nodiscard]] std::string url() const {
        return server_.url();
    }
    /// The printer's name for the shared file.
    [[nodiscard]] const std::string& filename() const;
    /// True once the share has stopped serving for idleness.
    [[nodiscard]] bool expired() const {
        return server_.expired();
    }

    [[nodiscard]] static LoopbackLimits default_limits() {
        LoopbackLimits limits;
        limits.idle_timeout_ms = kIdleTimeoutMs;
        return limits;
    }

  private:
    LanVideoShare(std::unique_ptr<IFileRangeReader> reader, std::string name,
                  const LoopbackLimits& limits, const std::string& lan_ipv4);

    std::unique_ptr<StreamedVideo> video_;
    StreamLoopbackServer server_;
};

} // namespace helix::timelapse
