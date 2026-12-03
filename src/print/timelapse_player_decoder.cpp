// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_player_decoder.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "helix_thread.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cmath>

namespace helix::timelapse {

namespace {

// How long a read waits before the worker looks at stop, pause and seek again.
constexpr int kReadPollMs = 50;

} // namespace

PlayerDecoder::~PlayerDecoder() {
    stop();
}

bool PlayerDecoder::start(Config config, Events events) {
    if (worker_.joinable()) {
        return false;
    }
    config_ = std::move(config);
    events_ = std::move(events);
    stop_.store(false);
    paused_ = false;
    paused_at_s_ = 0.0;
    pending_shift_s_ = 0.0;
    seek_to_.reset();
    generation_.store(0);
    exchange_.begin_generation(0);
    exchange_.clear();
    worker_ = helix::make_thread([this] { run(); });
    return true;
}

void PlayerDecoder::pause() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!paused_) {
        paused_ = true;
        paused_at_s_ = monotonic_seconds();
    }
}

void PlayerDecoder::resume() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (paused_) {
            // The clock, and every frame already queued, pick up where the pause left them.
            const double paused_for = monotonic_seconds() - paused_at_s_;
            pending_shift_s_ += paused_for;
            exchange_.shift_due(paused_for);
        }
        paused_ = false;
    }
    cv_.notify_all();
}

void PlayerDecoder::seek(double seconds) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        seek_to_ = std::max(0.0, seconds);
        // Frames and the end report of the run being replaced are stale from here.
        exchange_.begin_generation(generation_.fetch_add(1) + 1);
    }
    cv_.notify_all();
}

void PlayerDecoder::request_stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stop_.store(true);
    }
    if (config_.stream) {
        config_.stream->cancel();
    }
    cv_.notify_all();
}

void PlayerDecoder::stop() {
    request_stop();
    if (worker_.joinable()) {
        worker_.join();
    }
}

bool PlayerDecoder::wait_while_paused(std::unique_lock<std::mutex>& lock) {
    cv_.wait(lock, [this] { return !paused_ || stop_.load() || seek_to_.has_value(); });
    return stop_.load() || seek_to_.has_value();
}

const std::string& PlayerDecoder::label() const {
    return config_.stream ? config_.stream->name() : config_.path;
}

namespace {

/// A streamed run whose reads failed ends as Failed, not as the video's End:
/// a decoder reading through a dropped connection sees only a short file.
class StreamFaultSource : public FrameSource {
  public:
    StreamFaultSource(std::unique_ptr<FrameSource> inner, StreamedVideo& video)
        : inner_(std::move(inner)), video_(video) {}
    bool open(double start_s, FrameSize out, RawPixelFormat format) override {
        return inner_->open(start_s, out, format);
    }
    FrameRead next_frame(std::vector<uint8_t>& dst, int timeout_ms) override {
        const FrameRead read = inner_->next_frame(dst, timeout_ms);
        if (read == FrameRead::End && video_.fault() != StreamFault::None) {
            return FrameRead::Failed;
        }
        return read;
    }
    void close(bool interrupted) override {
        inner_->close(interrupted);
    }

  private:
    std::unique_ptr<FrameSource> inner_;
    StreamedVideo& video_;
};

} // namespace

void PlayerDecoder::run() {
    std::optional<VideoInfo> info;
    if (config_.probe) {
        info = config_.probe(stop_);
    } else if (config_.stream) {
        info = probe_stream(*config_.stream, stop_);
    } else {
        info = probe_video(config_.path, stop_);
    }
    if (stop_.load()) {
        return;
    }
    const FrameSize out = info ? fit_frame({info->width, info->height}, config_.box) : FrameSize{};
    if (!info || out.empty()) {
        spdlog::warn("[TimelapsePlayer] Could not read the video size of {}", label());
        if (events_.on_end) {
            events_.on_end(true, generation_.load());
        }
        return;
    }
    const double fps = effective_fps(info->fps);
    spdlog::info("[TimelapsePlayer] {}: {}x{} at {:.2f} fps, {:.1f}s; decoding at {}x{} {}",
                 label(), info->width, info->height, fps, info->duration_s, out.width, out.height,
                 ffmpeg_pix_fmt_name(config_.format));
    if (events_.on_info) {
        events_.on_info(*info, out);
    }

    std::unique_ptr<FrameSource> source;
    if (config_.make_source) {
        source = config_.make_source();
    } else if (config_.stream) {
        source = make_stream_frame_source(*config_.stream, stop_);
    } else {
        source = make_frame_source(config_.path, stop_);
    }
    if (source && config_.stream) {
        source = std::make_unique<StreamFaultSource>(std::move(source), *config_.stream);
    }
    if (!source) {
        spdlog::warn("[TimelapsePlayer] No decoder on this host for {}", label());
        if (events_.on_end) {
            events_.on_end(true, generation_.load());
        }
        return;
    }

    double start_s = 0.0;
    bool ever_decoded = false;
    uint64_t run_generation = generation_.load();
    while (!stop_.load()) {
        bool got_frame = false;
        bool failed = false;
        const bool interrupted =
            decode_from(*source, start_s, fps, out, run_generation, got_frame, failed);
        ever_decoded = ever_decoded || got_frame;
        if (stop_.load()) {
            break;
        }
        std::unique_lock<std::mutex> lock(mutex_);
        // A seek that landed after the last read makes this run's end stale.
        if (!interrupted && !seek_to_) {
            lock.unlock();
            if (events_.on_end) {
                events_.on_end(failed || !ever_decoded, run_generation);
            }
            lock.lock();
            // Ended: hold the last frame until a replay (a seek) or stop.
            cv_.wait(lock, [this] { return stop_.load() || seek_to_.has_value(); });
        }
        if (seek_to_) {
            start_s = *seek_to_;
            seek_to_.reset();
            paused_ = false;
            pending_shift_s_ = 0.0;
            run_generation = generation_.load();
        }
    }
}

bool PlayerDecoder::decode_from(FrameSource& source, double start_s, double fps, FrameSize out,
                                uint64_t generation, bool& got_frame, bool& failed) {
    if (!source.open(start_s, out, config_.format)) {
        spdlog::warn("[TimelapsePlayer] Could not start decoding {} at {:.1f}s", label(), start_s);
        failed = true;
        return false;
    }

    std::vector<uint8_t> frame;
    const auto base_index = static_cast<int64_t>(std::llround(start_s * fps));
    // Each frame goes to the UI one period before it is due, so the
    // presentation timer finds it waiting when its moment comes.
    const double lead_s = 1.0 / fps;
    int64_t n = 0;
    double anchor_s = monotonic_seconds();
    bool interrupted = false;

    // Wait out a pause; true when the run must stop reading (stop or seek).
    // Takes up any time the clock was paused for.
    auto settle = [&](std::unique_lock<std::mutex>& lock) {
        if (paused_ && wait_while_paused(lock)) {
            return true;
        }
        if (stop_.load() || seek_to_) {
            return true;
        }
        anchor_s += pending_shift_s_;
        pending_shift_s_ = 0.0;
        return false;
    };

    while (true) {
        {
            std::unique_lock<std::mutex> lock(mutex_);
            if (settle(lock)) {
                interrupted = true;
                break;
            }
        }

        const FrameRead read = source.next_frame(frame, kReadPollMs);
        if (read == FrameRead::Timeout) {
            continue;
        }
        if (read == FrameRead::End || read == FrameRead::Failed) {
            failed = read == FrameRead::Failed;
            break;
        }

        // Hold the frame until its hand-over time, waking for stop, seek and pause.
        while (!interrupted) {
            std::unique_lock<std::mutex> lock(mutex_);
            if (settle(lock)) {
                interrupted = true;
                break;
            }
            const PaceDecision pace = pace_frame(n, fps, monotonic_seconds() - anchor_s, lead_s);
            if (pace.reanchor) {
                // Decoding fell behind: this frame is due now, not in the past.
                anchor_s = monotonic_seconds() - static_cast<double>(n) / fps;
            }
            if (pace.wait_s <= 0.0) {
                break;
            }
            cv_.wait_for(lock, std::chrono::duration<double>(pace.wait_s),
                         [this] { return stop_.load() || seek_to_.has_value() || paused_; });
        }
        if (interrupted) {
            break;
        }
        exchange_.publish(frame, out, base_index + n, anchor_s + static_cast<double>(n) / fps,
                          monotonic_seconds(), generation);
        got_frame = true;
        ++n;
    }

    source.close(interrupted);
    return interrupted;
}

} // namespace helix::timelapse

#endif // HELIX_HAS_TIMELAPSE_VIEWER
