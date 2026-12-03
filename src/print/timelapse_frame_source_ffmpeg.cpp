// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The ffmpeg backend of the timelapse player: every build but Android's, whose
// CMake compiles src/print/timelapse_frame_source_android.cpp instead.

#include "timelapse_frame_source_ffmpeg.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "cloexec_pipe.h"
#include "core/run_capture.h"
#include "system/child_process.h"
#include "system/process_runner.h"
#include "timelapse_stream.h"
#include "timelapse_thumbnailer.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <poll.h>
#include <unistd.h>

namespace helix::timelapse {

namespace {

using Clock = std::chrono::steady_clock;

// A local file probes in well under a second; this bounds a stuck one.
constexpr int kProbeTimeoutSec = 10;
// ffmpeg exits on SIGTERM at once; the grace covers a loaded board.
constexpr auto kReapGrace = std::chrono::milliseconds(500);
constexpr auto kReapPoll = std::chrono::milliseconds(5);
// The decoder yields to Klipper and the UI.
constexpr int kDecoderNice = 10;

struct Child {
    pid_t pid = -1;
    int fd = -1;
};

/// Start @p args with stdout on a pipe, stdin and stderr on /dev/null.
Child spawn_reader(const std::vector<std::string>& args) {
    if (args.empty()) {
        return {};
    }
    // Built before fork: the child may only make async-signal-safe calls.
    std::vector<const char*> argv;
    argv.reserve(args.size() + 1);
    for (const auto& a : args) {
        argv.push_back(a.c_str());
    }
    argv.push_back(nullptr);

    int fds[2];
    if (!helix::open_cloexec_pipe(fds)) {
        return {};
    }
    ChildIo io;
    io.stdout_fd = fds[1];
    ChildOptions options;
    options.search_path = true;
    options.nice = kDecoderNice;
    // A crashed UI must not leave ffmpeg decoding into a dead pipe.
    options.die_with_parent = true;
    const pid_t pid = spawn_child(argv[0], argv.data(), nullptr, io, options);
    if (pid < 0) {
        const int spawn_errno = errno;
        ::close(fds[0]);
        ::close(fds[1]);
        errno = spawn_errno;
        return {};
    }
    ::close(fds[1]);
    return {pid, fds[0]};
}

} // namespace

// --- The backend ---

bool player_backend_available() {
    return ffmpeg_on_path();
}

std::unique_ptr<FrameSource> make_frame_source(const std::string& path,
                                               const std::atomic<bool>& /*cancel*/) {
    return std::make_unique<FfmpegFrameSource>(path);
}

std::optional<VideoInfo> probe_video(const std::string& path, const std::atomic<bool>& cancel) {
    const ProcessRunner run = cancellable_process_runner(cancel);
    const CommandResult probe = run(ffprobe_info_args(path), kProbeTimeoutSec);
    if (probe.succeeded()) {
        if (auto info = parse_ffprobe_info(probe.output)) {
            return info;
        }
    }
    if (cancel.load()) {
        return std::nullopt;
    }
    // No ffprobe (or it could not read the file): ffmpeg describes its input
    // before it complains that no output was named.
    const CommandResult header = run(ffmpeg_header_args(path), kProbeTimeoutSec);
    return parse_ffmpeg_header(header.output);
}

// ffmpeg and ffprobe read a stream through its loopback URL: the API key and
// the remote connection stay in this process, and only the URL's random token
// reaches the children's command lines.

bool stream_backend_available() {
    // An ffmpeg built without network protocols cannot read the loopback URL.
    // Its protocols never change while the app runs.
    static const bool reads_http = [] {
        if (!ffmpeg_on_path()) {
            return false;
        }
        int exit_code = -1;
        const bool found = ffmpeg_lists_input_protocol(
            helix::run_capture("ffmpeg -hide_banner -protocols 2>/dev/null", exit_code), "http");
        if (!found) {
            spdlog::info("[TimelapsePlayer] ffmpeg reads no http: remote videos are downloaded");
        }
        return found;
    }();
    return reads_http;
}

std::unique_ptr<FrameSource> make_stream_frame_source(StreamedVideo& video,
                                                      const std::atomic<bool>& /*cancel*/) {
    std::string url = video.loopback_url();
    if (url.empty()) {
        return nullptr;
    }
    return std::make_unique<FfmpegFrameSource>(std::move(url));
}

std::optional<VideoInfo> probe_stream(StreamedVideo& video, const std::atomic<bool>& cancel) {
    const std::string url = video.loopback_url();
    if (url.empty()) {
        return std::nullopt;
    }
    return probe_video(url, cancel);
}

// --- FfmpegFrameSource ---

FfmpegFrameSource::FfmpegFrameSource(std::string path, ArgvFn argv)
    : path_(std::move(path)), argv_(std::move(argv)) {}

FfmpegFrameSource::~FfmpegFrameSource() {
    close(true);
}

bool FfmpegFrameSource::open(double start_s, FrameSize out, RawPixelFormat format) {
    close(true);
    const auto args =
        argv_ ? argv_(start_s, out, format) : ffmpeg_decode_args(path_, start_s, out, format);
    const Child child = spawn_reader(args);
    if (child.pid < 0) {
        spdlog::error("[TimelapsePlayer] Could not start {}: {}", args.empty() ? "" : args[0],
                      strerror(errno));
        return false;
    }
    pid_ = child.pid;
    fd_ = child.fd;
    assembler_.emplace(frame_bytes(out, format));
    frames_ = 0;
    return true;
}

FrameRead FfmpegFrameSource::next_frame(std::vector<uint8_t>& dst, int timeout_ms) {
    if (fd_ < 0 || !assembler_) {
        return FrameRead::End;
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    while (true) {
        const auto left =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now());
        pollfd pfd{fd_, POLLIN, 0};
        const int ready = ::poll(&pfd, 1, static_cast<int>(std::max<int64_t>(0, left.count())));
        if (ready == 0) {
            return FrameRead::Timeout;
        }
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        const ssize_t got = ready > 0 ? read(fd_, assembler_->tail(), assembler_->want()) : -1;
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got <= 0) {
            return FrameRead::End; // end of stream, or the child is gone
        }
        if (assembler_->commit(static_cast<size_t>(got))) {
            dst.swap(assembler_->frame());
            ++frames_;
            return FrameRead::Frame;
        }
        if (Clock::now() >= deadline) {
            return FrameRead::Timeout;
        }
    }
}

void FfmpegFrameSource::close(bool interrupted) {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    if (pid_ < 0) {
        return;
    }
    // The pipe is closed, so a child still writing dies of SIGPIPE. One that
    // was cut off gets SIGTERM now, one at its own end of stream a grace to
    // exit first, and either gets SIGKILL after that.
    const auto deadline = interrupted ? Clock::now() : Clock::now() + kReapGrace;
    const ChildWaitResult reaped = terminate_and_reap(pid_, deadline, kReapGrace, kReapPoll);
    if (reaped.outcome == ChildWaitOutcome::WaitFailed) {
        spdlog::warn("[TimelapsePlayer] Could not reap decoder {}: {}", pid_,
                     strerror(reaped.wait_errno));
    }
    spdlog::debug("[TimelapsePlayer] Decoder {} done after {} frames{}", pid_, frames_,
                  interrupted ? " (interrupted)" : "");
    pid_ = -1;
    assembler_.reset();
}

} // namespace helix::timelapse

#endif // HELIX_HAS_TIMELAPSE_VIEWER
