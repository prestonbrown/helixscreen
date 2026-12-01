// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "sound_theme.h" // Waveform enum

#include <algorithm>
#include <atomic>
#include <cmath>
#include <string>

namespace helix::audio {

/// Filter type enum — replaces std::string to eliminate data race between
/// sequencer thread (writer) and audio render thread (reader).
enum class FilterType : int { NONE = 0, LOWPASS = 1, HIGHPASS = 2 };

/// Convert string to FilterType (for theme JSON parsing)
FilterType filter_type_from_string(const std::string& type);

/// Biquad filter state (Direct Form II Transposed)
struct BiquadFilter {
    float b0 = 1, b1 = 0, b2 = 0;
    float a1 = 0, a2 = 0;
    float z1 = 0, z2 = 0;
    bool active = false;
    FilterType current_type = FilterType::NONE;
    float current_cutoff = 0;
    float current_sample_rate = 0;
};

/// Generate waveform samples into buffer.
/// @param phase Modified in-place for continuity across calls.
void generate_samples(float* buffer, int num_samples, int sample_rate, Waveform wave, float freq,
                      float amplitude, float duty_cycle, float& phase);

/// ADSR amplitude (0..1) at `elapsed_ms` into a note lasting `total_ms`. Attack
/// ramps linearly; decay and release fall linearly, or with `exp_decay` along a
/// normalized exponential that still lands exactly on its target.
/// Inline: the sequencer, which the ESP32 firmware compiles, calls it, and this
/// header's .cpp is not in the firmware build.
inline float adsr_level(float attack_ms, float decay_ms, float sustain, float release_ms,
                        bool exp_decay, float elapsed_ms, float total_ms) {
    if (attack_ms <= 0 && decay_ms <= 0 && release_ms <= 0)
        return 1.0f;

    // Fraction of a fall still remaining at progress x: 1 at x=0, 0 at x=1.
    auto remaining = [exp_decay](float x) {
        x = std::clamp(x, 0.0f, 1.0f);
        if (!exp_decay)
            return 1.0f - x;
        constexpr float kRate = 5.0f; // about 99% of the fall is done at x=1
        const float tail = std::exp(-kRate);
        return (std::exp(-kRate * x) - tail) / (1.0f - tail);
    };

    const float release_start = total_ms - release_ms;
    if (elapsed_ms < attack_ms)
        return elapsed_ms / attack_ms;
    if (elapsed_ms < attack_ms + decay_ms) {
        const float x = (decay_ms > 0) ? (elapsed_ms - attack_ms) / decay_ms : 1.0f;
        return sustain + (1.0f - sustain) * remaining(x);
    }
    if (elapsed_ms < release_start)
        return sustain;
    const float x = (release_ms > 0) ? (elapsed_ms - release_start) / release_ms : 1.0f;
    return sustain * remaining(x);
}

/// Compute biquad coefficients for lowpass or highpass.
void compute_biquad_coeffs(BiquadFilter& f, FilterType type, float cutoff, float sample_rate);

/// Apply filter to buffer in-place.
void apply_filter(BiquadFilter& f, float* buffer, int num_samples);

/// Recompute filter coefficients only if parameters changed.
void update_filter_if_needed(BiquadFilter& f, FilterType type, float cutoff, float sample_rate);

} // namespace helix::audio
