// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#ifdef HELIX_DISPLAY_SDL

#include "../test_helpers/render_source_probe.h"
#include "sdl_sound_backend.h"
#include "sound_synthesis.h"

#include <SDL.h>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using Catch::Approx;

// Helpers

static constexpr int kSampleRate = 44100;
static constexpr int kSamples10ms = 441; // 10ms at 44100Hz

static float compute_rms(const float* buffer, int num_samples) {
    float sum_sq = 0;
    for (int i = 0; i < num_samples; i++) {
        sum_sq += buffer[i] * buffer[i];
    }
    return std::sqrt(sum_sq / num_samples);
}

// Init and quit of SDL's audio subsystem are balanced. A subsystem left up keeps SDL's own audio
// threads running into display teardown, where they can read a block the closed device freed.
TEST_CASE("SDL sound backend releases the audio subsystem on shutdown", "[sound][sdl][lifecycle]") {
    // Run with no sound hardware — CI machines have none.
    SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);

    // Another test in this shard may already hold an audio reference; what
    // matters is that we hand back exactly what we took.
    const Uint32 before = SDL_WasInit(SDL_INIT_AUDIO);

    {
        SDLSoundBackend backend;
        if (!backend.initialize()) {
            // No usable device even with the dummy driver. The failure path has
            // its own balance requirement, so assert that and stop.
            REQUIRE(SDL_WasInit(SDL_INIT_AUDIO) == before);
            SUCCEED("no audio device available; failure path left the refcount balanced");
            return;
        }

        REQUIRE(SDL_WasInit(SDL_INIT_AUDIO) != 0);
        backend.shutdown();

        REQUIRE(SDL_WasInit(SDL_INIT_AUDIO) == before);
    }

    // The destructor calls shutdown() a second time; it must stay balanced and
    // must not double-release.
    REQUIRE(SDL_WasInit(SDL_INIT_AUDIO) == before);
}

// The source captures a tracker its owner destroys as soon as
// clear_render_source() returns (prestonbrown/helixscreen#2010).
TEST_CASE("SDL clear_render_source waits out a render call in flight", "[sound][sdl][2161]") {
    SDL_setenv("SDL_AUDIODRIVER", "dummy", 1);
    helix::test::RenderSourceProbe probe;
    SDLSoundBackend backend;
    if (!backend.initialize()) {
        SKIP("no audio device available");
    }
    backend.set_render_source(probe.source());
    backend.resume();

    // A finished call behind it and one in flight: the clear has one whole
    // call in front of it and a measured length to compare with.
    REQUIRE(probe.wait_for_call_in_flight());

    // Waiting out the call in flight is bounded by that one call. The dummy
    // device paces its callbacks, so this pins the promise clear() makes to
    // the owner; the loop that never blocks is RenderSourceSlot's own case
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

TEST_CASE("each waveform generates its shape at the asked duty and amplitude", "[sound][sdl]") {
    struct Row {
        const char* name;
        Waveform wave;
        float amplitude;
        float duty;
        float samples[4]; // one period, a quarter apart
    };
    const Row rows[] = {
        {"square", Waveform::SQUARE, 1.0f, 0.5f, {1.0f, 1.0f, -1.0f, -1.0f}},
        {"square, long duty", Waveform::SQUARE, 1.0f, 0.75f, {1.0f, 1.0f, 1.0f, -1.0f}},
        {"saw, half", Waveform::SAW, 0.5f, 0.5f, {-0.5f, -0.25f, 0.0f, 0.25f}},
        {"triangle", Waveform::TRIANGLE, 1.0f, 0.5f, {1.0f, 0.0f, -1.0f, 0.0f}},
        {"sine", Waveform::SINE, 1.0f, 0.5f, {0.0f, 1.0f, 0.0f, -1.0f}},
        {"silent", Waveform::SINE, 0.0f, 0.5f, {0.0f, 0.0f, 0.0f, 0.0f}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        float buffer[4] = {};
        float phase = 0;
        helix::audio::generate_samples(buffer, 4, 4, row.wave, 1.0f, row.amplitude, row.duty,
                                       phase);
        for (int i = 0; i < 4; i++) {
            CAPTURE(i);
            CHECK(buffer[i] == Approx(row.samples[i]).margin(0.001f));
        }
    }
}

// Phase continuity

TEST_CASE("Phase continuity produces identical output to single call", "[sound][sdl]") {
    // Two half-calls should produce same output as one full call
    constexpr int total = kSamples10ms * 2;
    constexpr int half = kSamples10ms;

    std::vector<float> full_buf(total);
    std::vector<float> half1(half);
    std::vector<float> half2(half);

    float phase_full = 0;
    helix::audio::generate_samples(full_buf.data(), total, kSampleRate, Waveform::SINE, 440.0f,
                                   1.0f, 0.5f, phase_full);

    float phase_split = 0;
    helix::audio::generate_samples(half1.data(), half, kSampleRate, Waveform::SINE, 440.0f, 1.0f,
                                   0.5f, phase_split);
    helix::audio::generate_samples(half2.data(), half, kSampleRate, Waveform::SINE, 440.0f, 1.0f,
                                   0.5f, phase_split);

    for (int i = 0; i < half; i++) {
        REQUIRE(half1[i] == Approx(full_buf[i]).margin(0.0001f));
        REQUIRE(half2[i] == Approx(full_buf[half + i]).margin(0.0001f));
    }
}

TEST_CASE("the biquad filter cuts past its cutoff and passes inside it", "[sound][sdl]") {
    using helix::audio::FilterType;
    struct Row {
        const char* name;
        float tone_hz;
        FilterType type;
        float cutoff_hz;
        float min_kept; // share of the RMS that gets through
        float max_kept;
    };
    const Row rows[] = {
        {"low pass above cutoff", 10000.0f, FilterType::LOWPASS, 1000.0f, 0.0f, 0.1f},
        {"high pass below cutoff", 100.0f, FilterType::HIGHPASS, 1000.0f, 0.0f, 0.1f},
        {"wide open", 440.0f, FilterType::LOWPASS, 20000.0f, 0.95f, 1.05f},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        constexpr int num_samples = 4410; // 100ms
        std::vector<float> buffer(num_samples);
        float phase = 0;
        helix::audio::generate_samples(buffer.data(), num_samples, kSampleRate, Waveform::SINE,
                                       row.tone_hz, 1.0f, 0.5f, phase);
        const float before = compute_rms(buffer.data(), num_samples);

        helix::audio::BiquadFilter filter{};
        helix::audio::compute_biquad_coeffs(filter, row.type, row.cutoff_hz, kSampleRate);
        helix::audio::apply_filter(filter, buffer.data(), num_samples);

        const float kept = compute_rms(buffer.data(), num_samples) / before;
        CHECK(kept >= row.min_kept);
        CHECK(kept <= row.max_kept);
    }
}

#endif // HELIX_DISPLAY_SDL
