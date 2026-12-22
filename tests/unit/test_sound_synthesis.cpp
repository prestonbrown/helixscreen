// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_synthesis.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::audio;
using Catch::Approx;

static constexpr int kSampleRate = 44100;
static constexpr int kSamples10ms = 441;

static float compute_rms(const float* buffer, int num_samples) {
    float sum_sq = 0;
    for (int i = 0; i < num_samples; i++) {
        sum_sq += buffer[i] * buffer[i];
    }
    return std::sqrt(sum_sq / num_samples);
}

TEST_CASE("each waveform has its peak, level, duty and pitch", "[sound][synthesis]") {
    struct Row {
        const char* name;
        Waveform wave;
        float amplitude;
        float duty;
        float rms; // per unit amplitude
        float above_zero;
    };
    const Row rows[] = {
        {"square", Waveform::SQUARE, 1.0f, 0.5f, 1.0f, 0.5f},
        {"square, quarter duty", Waveform::SQUARE, 1.0f, 0.25f, 1.0f, 0.25f},
        {"saw", Waveform::SAW, 0.8f, 0.5f, 0.577f, 0.5f},
        {"triangle", Waveform::TRIANGLE, 0.9f, 0.5f, 0.577f, 0.5f},
        {"sine", Waveform::SINE, 1.0f, 0.5f, 0.707f, 0.5f},
        {"silent", Waveform::SINE, 0.0f, 0.5f, 0.0f, 0.0f},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        std::vector<float> buffer(kSampleRate); // 1 s of a 1 kHz tone
        float phase = 0;
        generate_samples(buffer.data(), kSampleRate, kSampleRate, r.wave, 1000.0f, r.amplitude,
                         r.duty, phase);
        int edges = 0;
        int above = 0;
        float peak = 0;
        float trough = 0;
        for (int i = 0; i < kSampleRate; ++i) {
            edges += i > 0 && buffer[i - 1] <= 0 && buffer[i] > 0;
            above += buffer[i] > 0;
            peak = std::max(peak, buffer[i]);
            trough = std::min(trough, buffer[i]);
        }
        CHECK(peak == Approx(r.amplitude).margin(0.05f));
        CHECK(trough == Approx(-r.amplitude).margin(0.05f));
        CHECK(compute_rms(buffer.data(), kSampleRate) == Approx(r.rms * r.amplitude).margin(0.01f));
        CHECK(static_cast<float>(above) / kSampleRate == Approx(r.above_zero).margin(0.05f));
        CHECK(edges == Approx(r.amplitude > 0 ? 1000 : 0).margin(20));
    }
}

// Phase continuity

TEST_CASE("Phase continuity: split calls match single call output", "[sound][synthesis]") {
    constexpr int total = kSamples10ms * 2;
    constexpr int half = kSamples10ms;

    std::vector<float> full_buf(total);
    std::vector<float> half1(half);
    std::vector<float> half2(half);

    float phase_full = 0;
    generate_samples(full_buf.data(), total, kSampleRate, Waveform::SINE, 440.0f, 1.0f, 0.5f,
                     phase_full);

    float phase_split = 0;
    generate_samples(half1.data(), half, kSampleRate, Waveform::SINE, 440.0f, 1.0f, 0.5f,
                     phase_split);
    generate_samples(half2.data(), half, kSampleRate, Waveform::SINE, 440.0f, 1.0f, 0.5f,
                     phase_split);

    for (int i = 0; i < half; i++) {
        REQUIRE(half1[i] == Approx(full_buf[i]).margin(0.0001f));
        REQUIRE(half2[i] == Approx(full_buf[half + i]).margin(0.0001f));
    }
}

TEST_CASE("filter_type_from_string reads a name, unknown ones as lowpass", "[sound][synthesis]") {
    const std::pair<const char*, FilterType> rows[] = {
        {"lowpass", FilterType::LOWPASS},
        {"highpass", FilterType::HIGHPASS},
        {"", FilterType::NONE},
        {"unknown_type", FilterType::LOWPASS},
    };
    for (const auto& [name, type] : rows) {
        CAPTURE(name);
        CHECK(filter_type_from_string(name) == type);
    }
}

TEST_CASE("a filter removes most of a tone on the far side of its cutoff", "[sound][synthesis]") {
    for (const auto& [type, freq] :
         {std::pair{FilterType::LOWPASS, 8000.0f}, {FilterType::HIGHPASS, 100.0f}}) {
        CAPTURE(freq);
        std::vector<float> buffer(4410); // 100 ms
        float phase = 0;
        generate_samples(buffer.data(), 4410, kSampleRate, Waveform::SINE, freq, 1.0f, 0.5f, phase);
        const float before = compute_rms(buffer.data(), 4410);

        BiquadFilter filter{};
        compute_biquad_coeffs(filter, type, 1000.0f, kSampleRate);
        apply_filter(filter, buffer.data(), 4410);

        // Under 10% of the energy remains.
        const float after = compute_rms(buffer.data(), 4410);
        CHECK(after * after < before * before * 0.1f);
    }
}

TEST_CASE("update_filter_if_needed does not recompute when params are unchanged",
          "[sound][synthesis]") {
    BiquadFilter filter{};
    update_filter_if_needed(filter, FilterType::LOWPASS, 1000.0f, kSampleRate);
    CHECK(filter.current_cutoff == Approx(1000.0f));

    filter.b0 = 99999.0f; // sentinel: survives only if nothing recomputes
    update_filter_if_needed(filter, FilterType::LOWPASS, 1000.0f, kSampleRate);
    CHECK(filter.b0 == Approx(99999.0f));
    update_filter_if_needed(filter, FilterType::LOWPASS, 500.0f, kSampleRate);
    CHECK(filter.b0 != Approx(99999.0f));
    CHECK(filter.current_cutoff == Approx(500.0f));
}

TEST_CASE("adsr_level: exponential decay falls faster than linear and lands on sustain",
          "[sound][synthesis]") {
    // attack 0, decay 10ms to 0.2, no release, 20ms note
    const float lin_mid = adsr_level(0, 10, 0.2f, 0, false, 5.0f, 20.0f);
    const float exp_mid = adsr_level(0, 10, 0.2f, 0, true, 5.0f, 20.0f);
    CHECK(lin_mid == Approx(0.6f));
    CHECK(exp_mid < 0.4f);
    CHECK(exp_mid > 0.2f);
    CHECK(adsr_level(0, 10, 0.2f, 0, true, 0.0f, 20.0f) == Approx(1.0f));
    CHECK(adsr_level(0, 10, 0.2f, 0, true, 9.999f, 20.0f) == Approx(0.2f).margin(0.01f));
    // Attack ramps linearly; sustain holds after the decay.
    CHECK(adsr_level(100, 0, 1.0f, 0, false, 50.0f, 200.0f) == Approx(0.5f));
    CHECK(adsr_level(10, 20, 0.6f, 10, false, 100.0f, 200.0f) == Approx(0.6f));
}

TEST_CASE("adsr_level: exponential release falls from sustain to silence", "[sound][synthesis]") {
    // sustain 0.5 held, release over the last 10ms of a 30ms note
    const float lin_mid = adsr_level(0, 0, 0.5f, 10, false, 25.0f, 30.0f);
    const float exp_mid = adsr_level(0, 0, 0.5f, 10, true, 25.0f, 30.0f);
    CHECK(lin_mid == Approx(0.25f));
    CHECK(exp_mid < 0.1f);
    CHECK(adsr_level(0, 0, 0.5f, 10, true, 30.0f, 30.0f) == Approx(0.0f).margin(1e-4f));
}

TEST_CASE("Noise wave is broadband within its amplitude", "[sound][synthesis]") {
    std::vector<float> buffer(kSamples10ms * 4);
    float phase = 0;
    generate_samples(buffer.data(), static_cast<int>(buffer.size()), kSampleRate, Waveform::NOISE,
                     440.0f, 0.5f, 0.5f, phase);
    float peak = 0;
    int crossings = 0;
    for (size_t i = 0; i < buffer.size(); ++i) {
        peak = std::max(peak, std::abs(buffer[i]));
        if (i > 0 && (buffer[i] > 0) != (buffer[i - 1] > 0))
            ++crossings;
    }
    CHECK(peak <= 0.5f);
    CHECK(compute_rms(buffer.data(), static_cast<int>(buffer.size())) > 0.2f);
    CHECK(crossings > static_cast<int>(buffer.size()) / 4); // a 440 Hz tone crosses ~35 times
}
