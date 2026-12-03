// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// Where the in-app timelapse player's frames come from. The player's worker
// (PlayerDecoder) paces, publishes, pauses and seeks; a FrameSource only turns
// one video file into packed raw frames. Each build compiles exactly one
// backend, which defines the free functions below: the ffmpeg child on Linux
// (timelapse_frame_source_ffmpeg.cpp), the NDK's MediaCodec on Android
// (src/print/timelapse_frame_source_android.cpp).

#include "helix_features.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "timelapse_playback.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace helix::timelapse {

class StreamedVideo;

/// What one next_frame() call produced.
enum class FrameRead {
    Frame,   ///< a whole frame is in the caller's buffer
    Timeout, ///< no whole frame within the wait; ask again
    End,     ///< the video ended
    Failed,  ///< the decoder stopped on an error; the run is over
};

/**
 * @brief Decodes one video file into packed frames of a fixed size and layout
 *
 * A run is open() at a start time, read with next_frame() until End, and
 * close()d; a seek is a close() and an open() at the new time. Frames before
 * the start time are never returned. One thread drives a source at a time.
 */
class FrameSource {
  public:
    virtual ~FrameSource() = default;

    /// Begin a run at @p start_s producing @p out frames in @p format. False
    /// when nothing could start; the run is then closed.
    virtual bool open(double start_s, FrameSize out, RawPixelFormat format) = 0;

    /// Wait up to @p timeout_ms for the next frame. On Frame, @p dst holds
    /// exactly frame_bytes(out, format) bytes; whatever buffer it held before
    /// may be kept for reuse.
    virtual FrameRead next_frame(std::vector<uint8_t>& dst, int timeout_ms) = 0;

    /// End the run and release what it holds. @p interrupted: the run was cut
    /// off (stop or seek) rather than read to its End. Idempotent.
    virtual void close(bool interrupted) = 0;
};

// --- The build's backend: exactly one source file defines these ---

/// Whether this host can decode timelapse videos at all. Cheap after the
/// first call.
[[nodiscard]] bool player_backend_available();

/// A source that decodes @p path, or null when this host has no backend.
/// @p cancel, set while open() is still starting a decoder, makes it give up
/// between attempts; it must outlive the source.
[[nodiscard]] std::unique_ptr<FrameSource> make_frame_source(const std::string& path,
                                                             const std::atomic<bool>& cancel);

/// The video's size, rate and duration. BLOCKING; ends early once @p cancel
/// turns true.
std::optional<VideoInfo> probe_video(const std::string& path, const std::atomic<bool>& cancel);

/// Whether this host can decode a video read by range from another host
/// (StreamedVideo). Where it cannot, a remote video is downloaded first.
[[nodiscard]] bool stream_backend_available();

/// A source that decodes @p video, which must outlive it; null when this host
/// cannot stream. @p cancel as make_frame_source().
[[nodiscard]] std::unique_ptr<FrameSource>
make_stream_frame_source(StreamedVideo& video, const std::atomic<bool>& cancel);

/// probe_video() for @p video. BLOCKING; ends early once @p cancel turns true
/// or the stream is cancelled.
std::optional<VideoInfo> probe_stream(StreamedVideo& video, const std::atomic<bool>& cancel);

} // namespace helix::timelapse

#endif // HELIX_HAS_TIMELAPSE_VIEWER
