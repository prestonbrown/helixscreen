// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HELIX_HAS_ALSA

#include "../test_helpers/render_source_probe.h"
#include "alsa_sound_backend.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

TEST_CASE("ALSASoundBackend::mono_to_stereo interleaves L=R", "[sound][alsa]") {
    std::vector<float> mono = {0.1f, 0.5f, -0.3f, 1.0f};
    std::vector<float> stereo(mono.size() * 2);

    ALSASoundBackend::mono_to_stereo(mono.data(), stereo.data(), mono.size());

    REQUIRE(stereo[0] == Catch::Approx(0.1f));
    REQUIRE(stereo[1] == Catch::Approx(0.1f));
    REQUIRE(stereo[2] == Catch::Approx(0.5f));
    REQUIRE(stereo[3] == Catch::Approx(0.5f));
    REQUIRE(stereo[4] == Catch::Approx(-0.3f));
    REQUIRE(stereo[5] == Catch::Approx(-0.3f));
    REQUIRE(stereo[6] == Catch::Approx(1.0f));
    REQUIRE(stereo[7] == Catch::Approx(1.0f));
}

TEST_CASE("ALSASoundBackend::float_to_s16 converts and clamps", "[sound][alsa]") {
    std::vector<float> src = {0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 1.5f, -1.5f, 2.0f, -100.0f};
    std::vector<int16_t> dst(src.size());

    ALSASoundBackend::float_to_s16(src.data(), dst.data(), src.size());

    CHECK(dst[0] == 0);
    CHECK(dst[1] >= 16381);
    CHECK(dst[1] <= 16385);
    CHECK(dst[2] <= -16381);
    CHECK(dst[2] >= -16385);
    const int16_t full_scale[] = {32767, -32767, 32767, -32767, 32767, -32767};
    for (size_t i = 3; i < src.size(); ++i) {
        CAPTURE(src[i]);
        CHECK(dst[i] == full_scale[i - 3]);
    }
}

// suspend()/resume() — idle parking + the resume handoff.
//
// resume() must not return until the render thread has completed a render pass:
// notes published while it is still parked are overwritten un-rendered.
//
// All tests use the ALSA "null" PCM plugin: a real in-process device with no
// hardware dependency, so the threading paths run against genuine snd_pcm_*
// calls deterministically.

namespace {

/// Render-source probe: counts passes through the render loop. Every pass
/// sleeps before setting the flag so a pass can never complete between
/// resume() returning and the assertion reading the flag — the assertion is
/// about ordering, not scheduling speed.
class RenderProbe {
  public:
    void operator()(float*, size_t, int) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        passes_.fetch_add(1, std::memory_order_relaxed);
        rendered_.store(true, std::memory_order_relaxed);
    }
    void reset() {
        rendered_.store(false, std::memory_order_relaxed);
    }
    bool rendered() const {
        return rendered_.load(std::memory_order_relaxed);
    }
    uint32_t passes() const {
        return passes_.load(std::memory_order_relaxed);
    }

  private:
    std::atomic<uint32_t> passes_{0};
    std::atomic<bool> rendered_{false};
};

/// The resume() contract is a BOUNDED synchronous handoff: production waits up
/// to 100ms for the render thread to ack one full pass, then deliberately
/// degrades to the old asynchronous resume rather than stall the sequencer on
/// a wedged render thread (ALSASoundBackend::resume()). Asserting that the
/// handoff always landed over-asserts — under a starved runner (96 shards) a
/// render pass can legitimately outlast the bound. A resume() that does not wait
/// returns with neither the ack nor the bound spent.
bool handoff_satisfied(const RenderProbe& probe, std::chrono::steady_clock::time_point t0) {
    if (probe.rendered())
        return true;
    // 80ms floor under the 100ms bound: wait_for never wakes before its
    // deadline without the predicate holding, and caller-side wake latency
    // only adds to the measured elapsed.
    return std::chrono::steady_clock::now() - t0 >= std::chrono::milliseconds(80);
}

/// Wait for the render thread to reach the idle park after suspend().
///
/// suspend() only sets a flag; the render thread drains and parks when it next
/// observes it, so parking is asynchronous. Inferring it from a quiet window of
/// the render source is unsound: a starved thread is quiet without having
/// parked, and its in-flight pass then acks a later resume() without rendering
/// for it. The backend's own parked signal has no such gap.
///
/// Returns the settled pass count, or std::nullopt if the thread never parked
/// inside the timeout, which is the real regression this guards.
std::optional<uint32_t>
wait_until_parked(const ALSASoundBackend& backend, const RenderProbe& probe,
                  std::chrono::milliseconds timeout = std::chrono::seconds(10)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (backend.is_parked())
            return probe.passes();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
}

} // namespace

TEST_CASE("ALSASoundBackend::suspend() parks the render thread", "[sound][alsa]") {
    ALSASoundBackend backend;
    REQUIRE(backend.initialize("null"));

    RenderProbe probe;
    backend.set_render_source([&probe](float* buf, size_t n, int sr) { probe(buf, n, sr); });
    std::this_thread::sleep_for(std::chrono::milliseconds(30));

    backend.suspend();

    const auto after_park = wait_until_parked(backend, probe);
    REQUIRE(after_park.has_value()); // suspend() never quiesced the render thread

    // And it must STAY parked, not merely pause between periods.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    REQUIRE(probe.passes() == *after_park);

    // And the park must not strand the device: the handoff still works.
    probe.reset();
    const auto handoff_t0 = std::chrono::steady_clock::now();
    backend.resume();
    REQUIRE(handoff_satisfied(probe, handoff_t0));

    backend.clear_render_source();
    backend.shutdown();
}

TEST_CASE("ALSASoundBackend::resume() handoff survives repeated suspend/resume cycles",
          "[sound][alsa]") {
    ALSASoundBackend backend;
    REQUIRE(backend.initialize("null"));

    RenderProbe probe;
    backend.set_render_source([&probe](float* buf, size_t n, int sr) { probe(buf, n, sr); });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));

    for (int i = 0; i < 10; ++i) {
        backend.suspend();
        REQUIRE(wait_until_parked(backend, probe).has_value());
        probe.reset();
        const auto handoff_t0 = std::chrono::steady_clock::now();
        backend.resume();
        REQUIRE(handoff_satisfied(probe, handoff_t0));
    }

    backend.clear_render_source();
    backend.shutdown();
}

// The source captures a tracker its owner destroys as soon as
// clear_render_source() returns (prestonbrown/helixscreen#2010).
TEST_CASE("ALSASoundBackend::clear_render_source waits out a render call in flight",
          "[sound][alsa][2161]") {
    helix::test::RenderSourceProbe probe;
    ALSASoundBackend backend;
    REQUIRE(backend.initialize("null"));
    backend.set_render_source(probe.source());

    // A finished call behind it and one in flight: the clear has one whole
    // call in front of it and a measured length to compare with.
    REQUIRE(probe.wait_for_call_in_flight());

    // Waiting out the call in flight is bounded by that one call. A clear that
    // had to take the source's mutex from the render loop, which takes it
    // again the moment it lets go, waited for a whole pass each time it lost
    // (prestonbrown/helixscreen#2161).
    const auto clear_started = std::chrono::steady_clock::now();
    backend.clear_render_source();
    const auto clear_wait = std::chrono::steady_clock::now() - clear_started;
    CHECK(helix::test::within_one_call(clear_wait, probe.last_call()));
    CHECK(probe.captured_gone());

    CHECK_FALSE(probe.in_call());
    CHECK(probe.no_call_after(probe.calls()));

    backend.shutdown();
}

// set_filter() runs on its caller's thread while the render thread applies
// the filter to the tracker's output. A plain build cannot show that race;
// this case is for ThreadSanitizer, which reports one on a filter nothing
// orders.
TEST_CASE("ALSASoundBackend::set_filter while a source renders leaves the render thread running",
          "[sound][alsa][filter]") {
    ALSASoundBackend backend;
    REQUIRE(backend.initialize("null"));
    backend.set_render_source([](float* buf, size_t frames, int) {
        for (size_t i = 0; i < frames; ++i) {
            buf[i] = 0.25f;
        }
    });

    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    while (std::chrono::steady_clock::now() < until) {
        backend.set_filter("lowpass", 1000.0f);
        backend.set_filter("highpass", 500.0f);
        backend.set_filter("", 0.0f);
    }

    // A filter change never parked the render thread.
    CHECK_FALSE(backend.is_parked());

    backend.clear_render_source();
    backend.shutdown();
}

// Most UI sounds are shorter than the start threshold, so the stream is still
// PREPARED when it parks; draining alone would discard them (#1337).
TEST_CASE("ALSASoundBackend: only a queued, unstarted stream is started before drain",
          "[sound][alsa]") {
    struct Row {
        snd_pcm_state_t state;
        bool queued;
        bool start;
    };
    const Row rows[] = {
        {SND_PCM_STATE_PREPARED, true, true}, {SND_PCM_STATE_PREPARED, false, false},
        {SND_PCM_STATE_RUNNING, true, false}, {SND_PCM_STATE_XRUN, true, false},
        {SND_PCM_STATE_SETUP, true, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.state, row.queued);
        CHECK(ALSASoundBackend::needs_start_before_drain(row.state, row.queued) == row.start);
    }
}

#endif // HELIX_HAS_ALSA
