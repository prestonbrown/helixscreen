// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// How one camera view session went, as telemetry counts it: whether the
/// stream started, the frame rate it reached, and the time it spent on
/// snapshot fallback. Header-only so the worker thread can feed a SessionProbe
/// without linking anything.

#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>

namespace helix::camera_telemetry {

/// Frame-rate buckets, as the `<service>:<field>` field names report them.
constexpr const char* kFpsBucketKeys[] = {"fps_lt1", "fps_1_5", "fps_5_10", "fps_10_20",
                                          "fps_20_plus"};
constexpr size_t kFpsBucketCount = sizeof(kFpsBucketKeys) / sizeof(kFpsBucketKeys[0]);

/// Every field a service reports, the fps buckets included.
constexpr const char* kFieldKeys[] = {"starts",  "start_failures", "fallback_sec", "fps_lt1",
                                      "fps_1_5", "fps_5_10",       "fps_10_20",    "fps_20_plus"};

/// A start whose first frame takes longer than this failed.
constexpr std::chrono::milliseconds kFirstFrameDeadline{10000};
/// A session shorter than this past its first frame has no frame rate.
constexpr std::chrono::milliseconds kMinRateWindow{2000};

using Clock = std::chrono::steady_clock;

/// What the stream's callbacks see, written from the stream thread.
struct SessionProbe {
    explicit SessionProbe(Clock::time_point started) : start(started) {}

    void frame(Clock::time_point at) {
        int64_t none = -1;
        first_frame_ms.compare_exchange_strong(
            none, std::chrono::duration_cast<std::chrono::milliseconds>(at - start).count(),
            std::memory_order_relaxed);
        frames.fetch_add(1, std::memory_order_relaxed);
    }
    void error() {
        if (frames.load(std::memory_order_relaxed) == 0) {
            error_before_frame.store(true, std::memory_order_relaxed);
        }
    }

    const Clock::time_point start;
    std::atomic<uint32_t> frames{0};
    std::atomic<int64_t> first_frame_ms{-1};
    std::atomic<bool> error_before_frame{false};
};

struct Summary {
    bool failed = false;
    /// Index into kFpsBucketKeys; empty when the session was too short to rate.
    std::optional<size_t> fps_bucket;
    uint32_t fallback_sec = 0;
};

inline size_t fps_bucket(double fps) {
    if (fps < 1.0)
        return 0;
    if (fps < 5.0)
        return 1;
    if (fps < 10.0)
        return 2;
    if (fps < 20.0)
        return 3;
    return 4;
}

/// The session @p probe saw, ended at @p end. @p fallback_since is when the
/// stream fell back to polling snapshots, if it did.
inline Summary summarize(const SessionProbe& probe, Clock::time_point end,
                         std::optional<Clock::time_point> fallback_since) {
    using std::chrono::milliseconds;
    Summary s;
    const auto session = std::chrono::duration_cast<milliseconds>(end - probe.start);
    const int64_t first = probe.first_frame_ms.load(std::memory_order_relaxed);
    if (first < 0) {
        // Leaving before the deadline without an error is the user's choice, not a failure.
        s.failed = probe.error_before_frame.load(std::memory_order_relaxed) ||
                   session >= kFirstFrameDeadline;
    } else {
        s.failed = milliseconds(first) > kFirstFrameDeadline;
        const auto rated = session - milliseconds(first);
        if (rated >= kMinRateWindow) {
            const uint32_t after_first = probe.frames.load(std::memory_order_relaxed) - 1;
            s.fps_bucket = fps_bucket(after_first * 1000.0 / static_cast<double>(rated.count()));
        }
    }
    if (fallback_since && *fallback_since < end) {
        s.fallback_sec = static_cast<uint32_t>(
            std::chrono::duration_cast<std::chrono::seconds>(end - *fallback_since).count());
    }
    return s;
}

} // namespace helix::camera_telemetry
