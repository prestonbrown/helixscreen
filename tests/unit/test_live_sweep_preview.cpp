// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/sweep_preview_fakes.h"
#include "core/update_queue.h"
#include "live_sweep_preview.h"
#include "moonraker_client_mock.h"

#include <chrono>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
using namespace helix::calibration::test;

namespace {

constexpr double kLeadS = 1.5;

SweepAxisGain peak_gain(float peak_hz) {
    return [peak_hz](float f) {
        const float d = (f - peak_hz) / 3.8f;
        const float level = 800.0f * std::sqrt(0.02f + 1.0f / (1.0f + d * d));
        return std::array<float, 3>{0.5f * level, 0.5f * level, 0.1f * level};
    };
}

SweepSynthSpec spec_for(SweepPlan plan) {
    SweepSynthSpec spec;
    spec.plan = plan;
    spec.drive_start_s = 1.7;
    spec.noise_mm_s2 = 30.0f;
    return spec;
}

LiveSweepTarget target_for(SweepPlan plan) {
    // FIXED_TMP_OK: read-only input: nothing listens at this socket
    return LiveSweepTarget{"/tmp/k.sock", "adxl345", plan};
}

void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

/// Plays a synthetic sweep into whatever source the preview attached,
/// with console hints leading the motion by kLeadS.
struct SweepPlayer {
    SweepSynthSpec spec;
    SweepSynth synth;

    explicit SweepPlayer(SweepSynthSpec s) : spec(s), synth(s, peak_gain(15.0f)) {}

    float hint_at(double t) const {
        const double f =
            spec.plan.freq_start_hz + spec.plan.hz_per_sec * (t + kLeadS - spec.drive_start_s);
        return std::floor(std::min(static_cast<float>(f), spec.plan.freq_end_hz));
    }

    /// One 300-sample batch; returns false once the source is gone.
    bool step(LiveSweepPreview& preview, SourceLog& log, bool drain_after = true) {
        const double t = synth.time_s();
        if (t + kLeadS >= spec.drive_start_s) {
            preview.note_console_frequency(hint_at(t));
        }
        AccelBatch batch;
        batch.samples = synth.next(300);
        if (log.last == nullptr) {
            // Before the first console line nothing is attached yet.
            return preview.state() == LiveSweepPreview::State::ARMED;
        }
        log.last->push(batch);
        if (drain_after) {
            drain();
        }
        return true;
    }

    void play_until(LiveSweepPreview& preview, SourceLog& log, double until_s) {
        while (synth.time_s() < until_s && step(preview, log)) {
        }
    }
};

/// A preview fed by a source the case drives by hand.
struct PreviewFixture : public LVGLTestFixture {
    SourceLog log;
    LiveSweepPreview preview;
    const SweepPlan plan{5.0f, 25.0f, 1.0f};
    PreviewFixture() {
        preview.set_source_factory(manual_factory(log));
    }
    void arm() {
        preview.arm(target_for(plan), [](const std::vector<SweepPoint>&) {});
    }
};

} // namespace

TEST_CASE_METHOD(PreviewFixture, "LiveSweepPreview::stop from inside on_points is final",
                 "[sweep_preview][session]") {
    int calls = 0;
    preview.arm(target_for(plan), [&](const std::vector<SweepPoint>&) {
        ++calls;
        preview.stop();
    });

    SweepPlayer player(spec_for(plan));
    player.play_until(preview, log, 1.7 + 20.0 + 2.0);
    CHECK(calls == 1);
    CHECK(preview.state() == LiveSweepPreview::State::IDLE);
    CHECK(log.stopped == 1);
    CHECK(log.created == 1);
}

TEST_CASE_METHOD(PreviewFixture, "LiveSweepPreview ends on a source error",
                 "[sweep_preview][session]") {
    helix::LogCapture capture;
    arm();

    SweepPlayer player(spec_for(plan));
    player.play_until(preview, log, 8.0);
    const size_t delivered = preview.points().size();
    REQUIRE(delivered > 0);
    REQUIRE(log.last != nullptr);
    log.last->fail("subscribe failed");
    drain();
    CHECK(preview.state() == LiveSweepPreview::State::DONE);
    CHECK(log.stopped == 1);
    CHECK(preview.points().size() == delivered);
    CHECK(capture.count_containing("subscribe failed") == 1);
}

TEST_CASE_METHOD(PreviewFixture, "LiveSweepPreview::finish stops after the grace",
                 "[sweep_preview][session]") {
    const SweepPlan long_plan{5.0f, 135.0f, 1.0f};
    preview.arm(target_for(long_plan), [](const std::vector<SweepPoint>&) {});

    SweepPlayer player(spec_for(long_plan));
    player.play_until(preview, log, 1.7 + 35.0); // the drive reaches 40 Hz
    REQUIRE(preview.state() == LiveSweepPreview::State::STREAMING);
    preview.finish();
    const double finish_at = player.synth.time_s();
    // One batch past the grace: the first batch after finish() sets the deadline.
    player.play_until(preview, log, finish_at + kPreviewFinishGraceS - 0.3);
    CHECK(preview.state() == LiveSweepPreview::State::STREAMING);
    player.play_until(preview, log, finish_at + kPreviewFinishGraceS + 0.3);
    CHECK(preview.state() == LiveSweepPreview::State::DONE);
    CHECK(log.stopped == 1);
}

TEST_CASE_METHOD(LVGLTestFixture, "LiveSweepPreview drops a real thread's points after stop",
                 "[sweep_preview][session][slow]") {
    const SweepPlan plan{5.0f, 135.0f, 1.0f};
    auto factory = [plan](const SweepPlan&) -> std::unique_ptr<IAccelBatchSource> {
        return std::make_unique<LoopBatchSource>(spec_for(plan), peak_gain(40.0f));
    };

    SECTION("stop") {
        LiveSweepPreview preview;
        preview.set_source_factory(factory);
        int calls = 0;
        preview.arm(target_for(plan), [&](const std::vector<SweepPoint>&) { ++calls; });
        // A fixed hint keeps 5..8.5 Hz in the search grid; the lock then holds.
        preview.note_console_frequency(8.0f);
        REQUIRE(preview.state() == LiveSweepPreview::State::STREAMING);

        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (calls == 0 && std::chrono::steady_clock::now() < deadline) {
            drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        REQUIRE(calls > 0);
        preview.stop();
        const int after_stop = calls;
        for (int i = 0; i < 20; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            drain();
        }
        CHECK(calls == after_stop);
    }

    SECTION("destruction while streaming") {
        auto preview = std::make_unique<LiveSweepPreview>();
        preview->set_source_factory(factory);
        preview->arm(target_for(plan), [](const std::vector<SweepPoint>&) {});
        preview->note_console_frequency(8.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        preview.reset();
        drain();
        SUCCEED("destroyed while streaming");
    }
}
