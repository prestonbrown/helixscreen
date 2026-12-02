// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_frame_source_ffmpeg.h"

#include <cerrno>
#include <string>
#include <sys/wait.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::timelapse;

// The source runs a real child process, but a shell producing bytes instead of
// ffmpeg: a 4x4 frame in the 32-bit layout is 64 bytes.
namespace {

constexpr size_t kFrameBytes = 4 * 4 * 4;
constexpr FrameSize kOut{4, 4};
constexpr int kWaitMs = 2000;

/// waitpid's view of @p pid: true once it is no longer our child to reap.
bool reaped(pid_t pid) {
    int status = 0;
    return waitpid(pid, &status, WNOHANG) < 0 && errno == ECHILD;
}

struct Shell {
    std::string script;
    std::vector<double> starts;

    FfmpegFrameSource::ArgvFn argv() {
        return [this](double start_s, FrameSize, RawPixelFormat) {
            starts.push_back(start_s);
            return std::vector<std::string>{"sh", "-c", script};
        };
    }
};

std::string head_bytes(size_t n) {
    return "exec head -c " + std::to_string(n) + " /dev/zero";
}

} // namespace

TEST_CASE("Ffmpeg source: the stream comes out as whole frames, then ends",
          "[timelapse][player][ffmpeg]") {
    Shell sh{head_bytes(kFrameBytes * 3)};
    FfmpegFrameSource source("/fake.mp4", sh.argv());
    REQUIRE(source.open(0.0, kOut, RawPixelFormat::Xrgb8888));
    const pid_t child = source.child_pid();
    REQUIRE(child > 0);

    std::vector<uint8_t> frame;
    int frames = 0;
    FrameRead read;
    while ((read = source.next_frame(frame, kWaitMs)) == FrameRead::Frame) {
        CHECK(frame.size() == kFrameBytes);
        ++frames;
    }
    CHECK(read == FrameRead::End);
    CHECK(frames == 3);

    source.close(false);
    CHECK(source.child_pid() == -1);
    CHECK(reaped(child));
}

TEST_CASE("Ffmpeg source: a cut-off last frame is not returned", "[timelapse][player][ffmpeg]") {
    Shell sh{head_bytes(kFrameBytes + 10)};
    FfmpegFrameSource source("/fake.mp4", sh.argv());
    REQUIRE(source.open(0.0, kOut, RawPixelFormat::Xrgb8888));
    std::vector<uint8_t> frame;
    CHECK(source.next_frame(frame, kWaitMs) == FrameRead::Frame);
    CHECK(source.next_frame(frame, kWaitMs) == FrameRead::End);
}

TEST_CASE("Ffmpeg source: a silent child is a timeout, not an end", "[timelapse][player][ffmpeg]") {
    Shell sh{"exec sleep 5"};
    FfmpegFrameSource source("/fake.mp4", sh.argv());
    REQUIRE(source.open(0.0, kOut, RawPixelFormat::Xrgb8888));
    const pid_t child = source.child_pid();
    std::vector<uint8_t> frame;
    CHECK(source.next_frame(frame, 10) == FrameRead::Timeout);

    source.close(true);
    CHECK(reaped(child));
}

TEST_CASE("Ffmpeg source: closing mid-stream kills and reaps the child",
          "[timelapse][player][ffmpeg]") {
    Shell sh{"exec cat /dev/zero"};
    FfmpegFrameSource source("/fake.mp4", sh.argv());
    REQUIRE(source.open(0.0, kOut, RawPixelFormat::Xrgb8888));
    const pid_t child = source.child_pid();
    std::vector<uint8_t> frame;
    REQUIRE(source.next_frame(frame, kWaitMs) == FrameRead::Frame);

    source.close(true);
    CHECK(source.child_pid() == -1);
    CHECK(reaped(child));
    CHECK(source.next_frame(frame, 10) == FrameRead::End);
}

TEST_CASE("Ffmpeg source: destroying it mid-stream reaps the child",
          "[timelapse][player][ffmpeg]") {
    Shell sh{"exec cat /dev/zero"};
    pid_t child = -1;
    {
        FfmpegFrameSource source("/fake.mp4", sh.argv());
        REQUIRE(source.open(0.0, kOut, RawPixelFormat::Xrgb8888));
        child = source.child_pid();
    }
    CHECK(reaped(child));
}

TEST_CASE("Ffmpeg source: reopening replaces the child with one at the new time",
          "[timelapse][player][ffmpeg]") {
    Shell sh{"exec cat /dev/zero"};
    FfmpegFrameSource source("/fake.mp4", sh.argv());
    REQUIRE(source.open(0.0, kOut, RawPixelFormat::Xrgb8888));
    const pid_t first = source.child_pid();

    REQUIRE(source.open(2.5, kOut, RawPixelFormat::Xrgb8888));
    CHECK(reaped(first));
    CHECK(source.child_pid() != first);
    REQUIRE(sh.starts.size() == 2);
    CHECK(sh.starts[1] == 2.5);
    std::vector<uint8_t> frame;
    CHECK(source.next_frame(frame, kWaitMs) == FrameRead::Frame);
}
