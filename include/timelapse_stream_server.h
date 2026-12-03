// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Serves one StreamedVideo over HTTP on 127.0.0.1, so a decoder child (ffmpeg)
// can read and seek it by range while the API key and the remote connection
// stay in this process. The URL carries a random token and the server answers
// nothing else: judge_loopback_request() in timelapse_stream.h holds the rules.

#include <atomic>
#include <cstdint>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace helix::timelapse {

class StreamedVideo;

class StreamLoopbackServer {
  public:
    /// Connections served at once; more are closed unanswered. A decoder that
    /// seeks opens its next connection before it closes the last.
    static constexpr int kMaxConnections = 4;
    /// A client has this long to send its request head.
    static constexpr int kHeadTimeoutMs = 5000;
    /// The largest request head read.
    static constexpr size_t kMaxHeadBytes = 8192;
    /// A client that takes no byte for this long is dropped.
    static constexpr int kSendIdleTimeoutMs = 10000;

    explicit StreamLoopbackServer(StreamedVideo& video);
    /// stop().
    ~StreamLoopbackServer();
    StreamLoopbackServer(const StreamLoopbackServer&) = delete;
    StreamLoopbackServer& operator=(const StreamLoopbackServer&) = delete;

    /// Bind 127.0.0.1 on a free port and start accepting. False when it cannot.
    bool start();
    /// Close every connection and join every thread. Idempotent.
    void stop();

    /// http://127.0.0.1:<port>/<token>/video.mp4
    [[nodiscard]] std::string url() const;

  private:
    struct Connection {
        int fd = -1;
        std::thread thread;
        std::atomic<bool> done{false};
    };

    void accept_loop();
    void serve(Connection& conn);
    /// Joins and forgets connections that finished. Caller holds conns_mutex_.
    void reap_locked();
    /// Waits for @p events on @p fd or the stop pipe; true when @p fd is ready.
    bool wait_fd(int fd, short events, int timeout_ms) const;
    bool send_all(int fd, const char* data, size_t len) const;

    StreamedVideo& video_;
    std::string token_;
    int port_ = 0;
    int listen_fd_ = -1;
    int stop_pipe_[2] = {-1, -1};
    std::thread accept_thread_;

    std::mutex conns_mutex_;
    std::list<std::unique_ptr<Connection>> conns_;
};

} // namespace helix::timelapse
