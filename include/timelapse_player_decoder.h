// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "helix_features.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "timelapse_frame_source.h"
#include "timelapse_playback.h"
#include "timelapse_stream.h"

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace helix::timelapse {

/**
 * @brief Decodes one video through the build's FrameSource into paced raw frames
 *
 * A worker thread (joined by stop() and the destructor) probes the video,
 * reads frames from a FrameSource and publishes each into exchange() one
 * frame period before it is due, stamped with its due time; the UI's own
 * timer shows it then. The worker paces against the monotonic clock and never
 * waits on the UI. Pause stops reading, so the source idles; a seek closes the
 * run and opens one at the new time. When the stream ends the worker waits for
 * a seek (replay) or stop. Every run is closed before the next opens and
 * before stop() returns.
 *
 * Every Events callback runs on the worker thread: marshal to the UI with
 * queue_update() or a LifetimeToken's defer().
 */
class PlayerDecoder {
  public:
    struct Events {
        /// The probe answered; frames will be @p out in size.
        std::function<void(const VideoInfo& info, FrameSize out)> on_info;
        /// Run @p generation's stream ended. @p failed: no video could be
        /// decoded at all. A report whose generation is older than
        /// generation() is from before a seek and is stale.
        std::function<void(bool failed, uint64_t generation)> on_end;
    };

    struct Config {
        std::string path; ///< a file on this host; unused when @c stream is set
        /// A video on another host, read by range. stop() cancels it, so a read
        /// stalled on the network returns instead of holding the join.
        std::shared_ptr<StreamedVideo> stream;
        FrameSize box; ///< the area frames are fitted into
        RawPixelFormat format = RawPixelFormat::Xrgb8888;
        /// Overrides probe_video(); tests use it to avoid the backend.
        std::function<std::optional<VideoInfo>(const std::atomic<bool>& cancel)> probe;
        /// Overrides make_frame_source(); tests stand in a fake source.
        std::function<std::unique_ptr<FrameSource>()> make_source;
    };

    PlayerDecoder() = default;
    ~PlayerDecoder();
    PlayerDecoder(const PlayerDecoder&) = delete;
    PlayerDecoder& operator=(const PlayerDecoder&) = delete;

    /// Start the worker. False when it is already running or could not start.
    bool start(Config config, Events events);
    void pause();
    void resume();
    /// Restart decoding at @p seconds; from an ended stream this replays.
    void seek(double seconds);
    /// Tell the worker to stop and cancel the stream's read in flight, without
    /// waiting for either. Any thread; never blocks.
    void request_stop();
    /// request_stop(), then join the worker, which closes the source's run. Idempotent.
    void stop();

    [[nodiscard]] FrameExchange& exchange() {
        return exchange_;
    }
    /// True when it plays a video on another host, read by range.
    [[nodiscard]] bool streams() const {
        return config_.stream != nullptr;
    }
    /// The current decode run: 0 from start(), one more for every seek.
    [[nodiscard]] uint64_t generation() const {
        return generation_.load();
    }

  private:
    void run();
    /// The video's name for logs: the path, or the stream's name.
    [[nodiscard]] const std::string& label() const;
    /// Decode one run of @p source from @p start_s; false when it ended on its own.
    bool decode_from(FrameSource& source, double start_s, double fps, FrameSize out,
                     uint64_t generation, bool& got_frame, bool& failed);
    /// Wait while paused; true when the run should stop reading (stop or seek).
    bool wait_while_paused(std::unique_lock<std::mutex>& lock);

    Config config_;
    Events events_;
    FrameExchange exchange_;

    std::mutex mutex_;
    std::condition_variable cv_;
    std::atomic<bool> stop_{false};
    bool paused_ = false;
    double paused_at_s_ = 0.0;     ///< monotonic_seconds() when the pause began
    double pending_shift_s_ = 0.0; ///< paused time the reading loop has not taken up
    std::optional<double> seek_to_;

    std::atomic<uint64_t> generation_{0};
    std::thread worker_;
};

} // namespace helix::timelapse

#endif // HELIX_HAS_TIMELAPSE_VIEWER
