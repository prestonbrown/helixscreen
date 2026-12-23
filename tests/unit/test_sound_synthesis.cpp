// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_synthesis.h"

#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::audio;
using Catch::Approx;

static constexpr int kSampleRate = 44100;

static float compute_rms(const float* buffer, int num_samples) {
    float sum_sq = 0;
    for (int i = 0; i < num_samples; i++) {
        sum_sq += buffer[i] * buffer[i];
    }
    return std::sqrt(sum_sq / num_samples);
}

// Phase continuity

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

TEST_CASE("adsr_level: exponential release falls from sustain to silence", "[sound][synthesis]") {
    // sustain 0.5 held, release over the last 10ms of a 30ms note
    const float lin_mid = adsr_level(0, 0, 0.5f, 10, false, 25.0f, 30.0f);
    const float exp_mid = adsr_level(0, 0, 0.5f, 10, true, 25.0f, 30.0f);
    CHECK(lin_mid == Approx(0.25f));
    CHECK(exp_mid < 0.1f);
    CHECK(adsr_level(0, 0, 0.5f, 10, true, 30.0f, 30.0f) == Approx(0.0f).margin(1e-4f));
}
