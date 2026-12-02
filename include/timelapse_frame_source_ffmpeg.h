// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "helix_features.h"

#if HELIX_HAS_TIMELAPSE_VIEWER

#include "timelapse_frame_source.h"

#include <functional>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace helix::timelapse {

/**
 * @brief A FrameSource that runs ffmpeg with its stdout on a pipe
 *
 * Each run is one ffmpeg child (ffmpeg_decode_args()) whose packed rawvideo
 * stream is cut into frames by a FrameAssembler. A reader that stops calling
 * next_frame() leaves ffmpeg blocked on the full pipe, costing nothing. close()
 * reaps the child before it returns.
 */
class FfmpegFrameSource : public FrameSource {
  public:
    /// The command a run starts; tests stand in a shell producing bytes.
    using ArgvFn = std::function<std::vector<std::string>(double start_s, FrameSize out,
                                                          RawPixelFormat format)>;

    explicit FfmpegFrameSource(std::string path, ArgvFn argv = {});
    ~FfmpegFrameSource() override;
    FfmpegFrameSource(const FfmpegFrameSource&) = delete;
    FfmpegFrameSource& operator=(const FfmpegFrameSource&) = delete;

    bool open(double start_s, FrameSize out, RawPixelFormat format) override;
    FrameRead next_frame(std::vector<uint8_t>& dst, int timeout_ms) override;
    void close(bool interrupted) override;

    /// The running child, or -1 between runs.
    [[nodiscard]] pid_t child_pid() const {
        return pid_;
    }

  private:
    std::string path_;
    ArgvFn argv_;
    pid_t pid_ = -1;
    int fd_ = -1;
    std::optional<FrameAssembler> assembler_;
    size_t frames_ = 0;
};

} // namespace helix::timelapse

#endif // HELIX_HAS_TIMELAPSE_VIEWER
