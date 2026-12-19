// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "timelapse_player_decoder.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::timelapse;
using namespace std::chrono_literals;

// The worker reads an in-process FrameSource that hands out zeroed frames as
// fast as they are asked for: a 4x4 frame in the 32-bit layout is 64 bytes.
namespace {

template <typename Pred> bool wait_until(Pred pred, std::chrono::milliseconds limit = 3000ms) {
    const auto deadline = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(2ms);
    }
    return pred();
}

/// What the fake source was asked to do, shared with the test.
struct SourceLog {
    std::mutex mutex;
    std::vector<double> opens;            ///< start time of every open()
    std::vector<bool> closes_interrupted; ///< close() of an open run, in order
    bool open_now = false;
    int frames_per_run = -1; ///< -1: endless
    bool fail_open = false;
    bool fail_at_end = false; ///< the run ends in Failed instead of End

    size_t closes() {
        std::lock_guard<std::mutex> lock(mutex);
        return closes_interrupted.size();
    }
    size_t open_count() {
        std::lock_guard<std::mutex> lock(mutex);
        return opens.size();
    }
};

class FakeSource : public FrameSource {
  public:
    explicit FakeSource(std::shared_ptr<SourceLog> log) : log_(std::move(log)) {}
    // Destruction closes nothing in the log: only the decoder's own close()
    // calls count, so the cases see whether it closed each run.
    ~FakeSource() override = default;
    bool open(double start_s, FrameSize out, RawPixelFormat format) override {
        std::lock_guard<std::mutex> lock(log_->mutex);
        log_->opens.push_back(start_s);
        if (log_->fail_open) {
            return false;
        }
        log_->open_now = true;
        left_ = log_->frames_per_run;
        fail_at_end_ = log_->fail_at_end;
        bytes_ = frame_bytes(out, format);
        return true;
    }
    FrameRead next_frame(std::vector<uint8_t>& dst, int) override {
        if (left_ == 0) {
            return fail_at_end_ ? FrameRead::Failed : FrameRead::End;
        }
        if (left_ > 0) {
            --left_;
        }
        dst.assign(bytes_, 0);
        return FrameRead::Frame;
    }
    void close(bool interrupted) override {
        std::lock_guard<std::mutex> lock(log_->mutex);
        if (log_->open_now) {
            log_->open_now = false;
            log_->closes_interrupted.push_back(interrupted);
        }
    }

  private:
    std::shared_ptr<SourceLog> log_;
    int left_ = 0;
    bool fail_at_end_ = false;
    size_t bytes_ = 0;
};

struct Harness {
    PlayerDecoder decoder;
    std::shared_ptr<SourceLog> source = std::make_shared<SourceLog>();
    std::atomic<int> ends{0};
    std::atomic<bool> failed{false};
    std::atomic<uint64_t> last_end_generation{999};

    PlayerDecoder::Config config(double fps = 200.0, bool probe_ok = true,
                                 bool has_backend = true) {
        PlayerDecoder::Config c;
        c.path = "/fake.mp4";
        c.box = {4, 4};
        c.format = RawPixelFormat::Xrgb8888;
        c.probe = [fps, probe_ok](const std::atomic<bool>&) -> std::optional<VideoInfo> {
            if (!probe_ok) {
                return std::nullopt;
            }
            return VideoInfo{4, 4, fps, 10.0};
        };
        auto log = source;
        c.make_source = [log, has_backend]() -> std::unique_ptr<FrameSource> {
            if (!has_backend) {
                return nullptr;
            }
            return std::make_unique<FakeSource>(log);
        };
        return c;
    }

    PlayerDecoder::Events events() {
        PlayerDecoder::Events e;
        e.on_end = [this](bool f, uint64_t generation) {
            failed.store(f);
            last_end_generation.store(generation);
            ends.fetch_add(1);
        };
        return e;
    }

    uint64_t published() const {
        return const_cast<PlayerDecoder&>(decoder).exchange().stats().published;
    }
};

} // namespace

TEST_CASE("Decoder: closing mid-playback stops the worker and closes the run",
          "[timelapse][player][decoder]") {
    Harness h;
    REQUIRE(h.decoder.start(h.config(), h.events()));
    REQUIRE(wait_until([&] { return h.published() > 2; }));

    h.decoder.stop();

    {
        std::lock_guard<std::mutex> lock(h.source->mutex);
        CHECK_FALSE(h.source->open_now);
        REQUIRE(h.source->closes_interrupted.size() == 1);
        CHECK(h.source->closes_interrupted[0]);
    }
    CHECK(h.ends.load() == 0);
    const uint64_t after_stop = h.published();
    std::this_thread::sleep_for(20ms);
    CHECK(h.published() == after_stop);
}

TEST_CASE("Decoder: destroying it mid-playback closes the run", "[timelapse][player][decoder]") {
    std::shared_ptr<SourceLog> log;
    {
        Harness h;
        log = h.source;
        REQUIRE(h.decoder.start(h.config(), h.events()));
        REQUIRE(wait_until([&] { return h.published() > 0; }));
    }
    std::lock_guard<std::mutex> lock(log->mutex);
    CHECK_FALSE(log->open_now);
    CHECK(log->closes_interrupted.size() == 1);
}

TEST_CASE("Decoder: a stream that ends reports it, and a seek replays it",
          "[timelapse][player][decoder]") {
    Harness h;
    h.source->frames_per_run = 3;
    REQUIRE(h.decoder.start(h.config(), h.events()));
    REQUIRE(wait_until([&] { return h.ends.load() == 1; }));
    CHECK_FALSE(h.failed.load());
    CHECK(h.published() == 3);
    {
        std::lock_guard<std::mutex> lock(h.source->mutex);
        REQUIRE(h.source->closes_interrupted.size() == 1);
        CHECK_FALSE(h.source->closes_interrupted[0]);
    }

    h.decoder.seek(0.0);
    REQUIRE(wait_until([&] { return h.ends.load() == 2; }));
    CHECK(h.published() == 6);
}

TEST_CASE("Decoder: a decoder error after frames reports a failure, not an end",
          "[timelapse][player][decoder]") {
    Harness h;
    h.source->frames_per_run = 3;
    h.source->fail_at_end = true;
    REQUIRE(h.decoder.start(h.config(), h.events()));
    REQUIRE(wait_until([&] { return h.ends.load() == 1; }));
    CHECK(h.published() == 3);
    CHECK(h.failed.load());
}

TEST_CASE("Decoder: a video it cannot probe fails without opening the source",
          "[timelapse][player][decoder]") {
    Harness h;
    REQUIRE(h.decoder.start(h.config(200.0, false), h.events()));
    REQUIRE(wait_until([&] { return h.ends.load() == 1; }));
    CHECK(h.failed.load());
    CHECK(h.source->open_count() == 0);
}

TEST_CASE("Decoder: a host with no backend fails the video", "[timelapse][player][decoder]") {
    Harness h;
    REQUIRE(h.decoder.start(h.config(200.0, true, false), h.events()));
    REQUIRE(wait_until([&] { return h.ends.load() == 1; }));
    CHECK(h.failed.load());
}

TEST_CASE("Decoder: a source that cannot open the video is a failure",
          "[timelapse][player][decoder]") {
    Harness h;
    h.source->fail_open = true;
    REQUIRE(h.decoder.start(h.config(), h.events()));
    REQUIRE(wait_until([&] { return h.ends.load() == 1; }));
    CHECK(h.failed.load());
    CHECK(h.published() == 0);
}

TEST_CASE("Decoder: a stream that ends before its first frame is a failure",
          "[timelapse][player][decoder]") {
    Harness h;
    h.source->frames_per_run = 0;
    REQUIRE(h.decoder.start(h.config(), h.events()));
    REQUIRE(wait_until([&] { return h.ends.load() == 1; }));
    CHECK(h.failed.load());
}

TEST_CASE("Decoder: pause stops frames and resume brings them back",
          "[timelapse][player][decoder]") {
    Harness h;
    REQUIRE(h.decoder.start(h.config(), h.events()));
    REQUIRE(wait_until([&] { return h.published() > 2; }));

    h.decoder.pause();
    std::this_thread::sleep_for(20ms); // a frame already waiting may still land
    const uint64_t paused_at = h.published();
    std::this_thread::sleep_for(40ms);
    CHECK(h.published() == paused_at);

    h.decoder.resume();
    CHECK(wait_until([&] { return h.published() > paused_at + 2; }));
}

TEST_CASE("Decoder: a seek reopens the source at the new time and numbers frames from it",
          "[timelapse][player][decoder]") {
    Harness h;
    REQUIRE(h.decoder.start(h.config(100.0), h.events()));
    REQUIRE(wait_until([&] { return h.published() > 0; }));

    h.decoder.seek(2.0);
    REQUIRE(wait_until([&] { return h.source->open_count() == 2; }));
    {
        std::lock_guard<std::mutex> lock(h.source->mutex);
        CHECK(h.source->opens[1] == 2.0);
        // The first run was cut off before the second opened.
        REQUIRE(h.source->closes_interrupted.size() == 1);
        CHECK(h.source->closes_interrupted[0]);
    }

    int64_t index = -1;
    REQUIRE(wait_until([&] {
        return h.decoder.exchange().consume_due(
            monotonic_seconds() + 100.0, [&](const uint8_t*, FrameSize, int64_t i) { index = i; });
    }));
    CHECK(index >= 200);
}

TEST_CASE("Decoder: each end report names its run, and a seek starts a newer one",
          "[timelapse][player][decoder]") {
    Harness h;
    h.source->frames_per_run = 3;
    REQUIRE(h.decoder.start(h.config(), h.events()));
    REQUIRE(wait_until([&] { return h.ends.load() == 1; }));
    const uint64_t first = h.last_end_generation.load();
    CHECK(first == h.decoder.generation());

    h.decoder.seek(0.0);
    // From here the first run's end is stale: the overlay drops it.
    CHECK(h.decoder.generation() > first);
    REQUIRE(wait_until([&] { return h.ends.load() == 2; }));
    CHECK(h.last_end_generation.load() == h.decoder.generation());
}

// [slow]: the pause has to outlast the pacer's lateness limit on the real clock.
TEST_CASE("Decoder: a pause longer than the lateness limit resumes on the same clock",
          "[timelapse][player][decoder][slow]") {
    // 20 fps: a 50 ms period, so the clock math shows above scheduling noise.
    Harness h;
    constexpr double kPeriod = 1.0 / 20.0;
    REQUIRE(h.decoder.start(h.config(20.0), h.events()));
    REQUIRE(wait_until([&] { return h.published() > 3; }));

    h.decoder.pause();
    std::this_thread::sleep_for(450ms); // past max_late_s
    const uint64_t before = h.published();
    const double resumed_at = monotonic_seconds();
    h.decoder.resume();

    // Every frame queued before the pause moved with it. Nothing consumes
    // here, so the queue holds up to its three slots around the pause moment;
    // unshifted they would sit the whole pause (450 ms) in the past.
    for (double due : h.decoder.exchange().due_times()) {
        CHECK(due > resumed_at - 3 * kPeriod);
    }
    // The first frame decoded after the resume keeps its place on the clock
    // (one period or more ahead), instead of restarting the clock at "now".
    REQUIRE(wait_until([&] { return h.published() > before; }));
    const auto due = h.decoder.exchange().due_times();
    const auto fresh = std::min<size_t>(h.published() - before, due.size());
    REQUIRE(fresh > 0);
    CHECK(due[due.size() - fresh] >= resumed_at + 0.5 * kPeriod);
}
