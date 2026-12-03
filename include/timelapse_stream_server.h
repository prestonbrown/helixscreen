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
};

class StreamLoopbackServer {
  public:
    /// How long accept waits before it retries when the process is out of descriptors.
    static constexpr int kAcceptBackoffMs = 100;

    explicit StreamLoopbackServer(StreamedVideo& video, LoopbackLimits limits = {});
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
    LoopbackLimits limits_;
    std::string token_;
    int port_ = 0;
    int listen_fd_ = -1;
    int stop_pipe_[2] = {-1, -1};
    std::thread accept_thread_;

    std::mutex conns_mutex_;
    std::list<std::unique_ptr<Connection>> conns_;
};

} // namespace helix::timelapse
