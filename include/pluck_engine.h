// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "belt_tension_types.h"

#include <cstddef>
#include <vector>

/**
 * @file pluck_engine.h
 * @brief Belt tone from one pluck: the tone and twice the tone, scored together
 *
 * A plucked belt span rings at its tone F, and it pulls on the carriage twice per
 * swing, so the toolhead accelerometer hears it at F and at 2F. Which of the two is
 * louder depends on the sensor and its mount; on the reference Voron 2F is the
 * louder line on belt A. The toolhead and the frame ring too, at their own lines,
 * with nothing at twice them. So the reading is the F where F and 2F together stand
 * highest above the noise, never the loudest line.
 *
 * The method follows Chordata (github.com/HydrateFrequently/Chordata,
 * chordata_belts.py, pluck_freq; GPL-3.0-or-later), where its values were set
 * on real recordings checked against a microphone.
 *
 * The spectrum is read in kFineStepHz steps (the DFT evaluated between the FFT
 * bins, the same as zero padding), and the peak is placed by parabolic
 * interpolation on the log spectrum: the two belts of a printer are often a few Hz
 * apart and are matched to a fraction of a Hz, which a 2 Hz bin cannot show.
 */

namespace helix::calibration {

/// Spectrum step. Chordata pads its FFT to about 0.1 Hz bins.
inline constexpr float kFineStepHz = 0.1f;

/// Where the tone is looked for, as a share of the target frequency.
inline constexpr float kToneBandLo = 0.55f;
inline constexpr float kToneBandHi = 1.5f;

/// The stronger of F and 2F must stand this far above the noise at its frequency,
/// and the weaker this far: a clear line, plus evidence of the other.
inline constexpr float kStrongDb = 12.0f;
inline constexpr float kWeakDb = 6.0f;

/// Half-width of the running median that stands in for a noise spectrum when no
/// quiet recording exists. Wide enough that a few lines inside it leave the median
/// on the noise between them.
inline constexpr float kSelfNoiseHalfWidthHz = 40.0f;

/// Power at evenly spaced frequencies: power[i] is at lo_hz + i * step_hz.
struct FineSpectrum {
    float lo_hz = 0.0f;
    float step_hz = 0.0f;
    std::vector<float> power;

    [[nodiscard]] float freq(size_t i) const {
        return lo_hz + static_cast<float>(i) * step_hz;
    }
    /// Index nearest freq_hz, clamped into the spectrum. Requires a non-empty spectrum.
    [[nodiscard]] size_t index(float freq_hz) const;
    [[nodiscard]] bool empty() const {
        return power.empty();
    }
};

/**
 * @brief Power summed over the three axes, each less its mean and Hann-windowed
 * @return empty for fewer than 4 samples, a non-positive rate or step, or an empty
 *         band; the band is clamped to Nyquist
 */
FineSpectrum fine_spectrum(const std::vector<AccelSample>& samples, float sample_rate, float lo_hz,
                           float hi_hz, float step_hz = kFineStepHz);

/**
 * @brief Noise estimate from a spectrum's own running median
 *
 * The stand-in for a quiet recording: the median power within half_width_hz of
 * each frequency. Lines are narrow against that width, so the median sits on the
 * noise between them.
 */
std::vector<float> running_median_noise(const FineSpectrum& spectrum, float half_width_hz);

/// Which line placed the reading.
enum class PluckLine {
    TONE,       ///< the tone itself
    TWICE_TONE, ///< twice the tone, halved: the cleaner of the two
};

struct PluckReading {
    float frequency_hz = 0.0f;
    float tone_db = 0.0f;  ///< F over the noise
    float twice_db = 0.0f; ///< 2F over the noise
    PluckLine line = PluckLine::TONE;
    /// A tone was found in the band at all. A reading can be found and still fail
    /// the strength rule; frequency_hz then says where the best candidate was.
    bool found = false;
    /// The stronger of F and 2F clears kStrongDb and the weaker kWeakDb.
    bool clear = false;
};

/**
 * @brief Read the belt tone from one pluck's ringing
 *
 * @param samples The ringing, onset already skipped
 * @param target_hz The tone the belt should ring at; the tone is looked for in
 *        target * [kToneBandLo, kToneBandHi]
 * @param noise Noise power per bin of the same spectrum (the same window length,
 *        lo, step and size), from a quiet recording. Null: the spectrum's own
 *        running median (running_median_noise) is used.
 */
PluckReading read_pluck(const std::vector<AccelSample>& samples, float sample_rate, float target_hz,
                        const std::vector<float>* noise = nullptr);

/// The band read_pluck computes for a target: the tone band and twice it, with a
/// margin for the self-noise median. A noise spectrum handed to read_pluck must
/// cover exactly this band.
void pluck_spectrum_band(float target_hz, float* lo_hz, float* hi_hz);

} // namespace helix::calibration
