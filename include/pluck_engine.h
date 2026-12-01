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
 * The spectrum is read in steps of at most kFineStepHz (an FFT zero-padded to a
 * power of two, 0.095 Hz at 3105 samples/s), and the peak is placed by parabolic
 * interpolation on the log spectrum: the two belts of a printer are often a few Hz
 * apart and are matched to a fraction of a Hz, which a 2 Hz bin cannot show.
 */

namespace helix::calibration {

/// Largest spectrum step. Chordata pads its FFT to about 0.1 Hz bins.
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

/// Power at evenly spaced frequencies: power[i] is at lo_hz + i * step_hz. Two
/// spectra of one sample rate share a grid.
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
 *
 * The bins of an FFT zero-padded to the smallest power of two that holds the samples
 * and steps no wider than step_hz, from the first at or above lo_hz to the last at or
 * below hi_hz.
 *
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
    /// The stronger of F and 2F clears kStrongDb and the weaker kWeakDb, and it is no
    /// knock.
    bool clear = false;
    /// A clear tone that dies within kKnockTauS with no belt's pull at twice it: a
    /// knock on the toolhead or the frame, not a pluck.
    bool knock = false;
};

/// A steady line stands this far over the floor around it (9 dB: a quiet recording
/// gives few windows, so noise steps scatter).
inline constexpr float kSteadyLineOverFloor = 8.0f;
/// A steady line's core: the steps within this ratio (6 dB) of its top.
inline constexpr float kSteadyCoreDrop = 4.0f;
/// Masked either side of a steady line's core: a fan's speed wanders.
inline constexpr float kSteadyWanderHz = 1.0f;
/// Half-width of the floor a steady line is measured against.
inline constexpr float kSteadyFloorHalfWidthHz = 20.0f;
/// Longest window steady lines are found in: long windows keep a line narrow, so a
/// belt a few Hz from a fan stays readable.
inline constexpr float kSteadyWindowS = 1.0f;
/// A steady line this far over the floor around it, on the tone or twice it, hides
/// the belt: a hum to warn about.
inline constexpr float kHumDb = 15.0f;

/**
 * @brief What the accelerometer hears with nobody touching the printer
 *
 * Learned from a quiet recording before the plucks, for one target and one pluck
 * window length: every threshold is judged against it, step by step, so a sensor's
 * mount and a fan's line count the same in the pluck as before it.
 */
struct PluckBackground {
    /// Median power per step over the quiet recording's windows of the pluck
    /// window's length, on the grid read_pluck uses for the same target.
    FineSpectrum noise;
    /// Steps on a steady line's core, widened by kSteadyWanderHz.
    std::vector<bool> steady;
    /// Each steady line's frequency and its height over the floor around it, in dB.
    struct Line {
        float freq_hz;
        float over_floor_db;
    };
    std::vector<Line> lines;
    float window_s = 0.0f;

    [[nodiscard]] bool valid() const {
        return !noise.empty();
    }
};

/**
 * @brief Learn the background from a quiet recording
 *
 * @param quiet At least one pluck window of samples, with nothing plucked
 * @param window_samples The length of the windows read_pluck will be given
 * @return an invalid background for a recording shorter than one window, or
 *         degenerate rate or target
 */
PluckBackground learn_background(const std::vector<AccelSample>& quiet, float sample_rate,
                                 float target_hz, size_t window_samples);

/**
 * @brief Steady lines close enough to the tone or twice it to hide the belt
 *
 * Within one window's resolution plus 1 Hz of the target or twice it, and
 * kHumDb over the floor. The user turns that fan off, or measures anyway.
 */
std::vector<float> hum_near_tone(const PluckBackground& background, float target_hz);

/// Least and most a toolhead line is guarded either side: a stiff toolhead rings in
/// a sharp line, a damped one in a broad line guarded half its width.
inline constexpr float kTapGuardHz = 2.0f;
inline constexpr float kGuardMaxHz = 8.0f;
/// Good taps that make a fingerprint.
inline constexpr int kTapsNeeded = 3;
/// A line dying faster than this (s to 1/e of its level) is a knock, not a belt.
inline constexpr float kKnockTauS = 0.2f;
/// A line at twice a fast-dying line this far under it (dB) is the knock's click, not
/// a belt's pull.
inline constexpr float kPullGapDb = 12.0f;
/// A tone and its octave whose scores are this close (log1p units, as the pick is
/// scored) are a tie, settled by the belt's last reading.
inline constexpr float kOctaveTie = 0.7f;

/// What a session knows about a belt that one pluck cannot tell.
struct PluckHints {
    /// This belt's last reading, 0 for none: between a tone and its octave that score
    /// within kOctaveTie and ring alike, the one nearer it.
    float prev_hz = 0.0f;
    /// A clear tone dying within kKnockTauS with its pull further under it than this
    /// (dB) is a knock.
    float pull_gap_db = kPullGapDb;
};
/// A belt's tone rings at least this much longer than twice it: the pull goes with
/// the swing squared, so it dies twice as fast. A pick whose half rings that much
/// longer was the belt's 2F, and a pick that dies faster than twice it is no tone.
inline constexpr float kHarmonicTauRatio = 1.4f;

/// One line the toolhead rings at by itself.
struct ToolheadLine {
    float freq_hz = 0.0f;
    float tau_s = 0.0f;    ///< ring time, to 1/e of its level
    float width_hz = 0.0f; ///< full width 6 dB down
    float guard_hz = 0.0f; ///< read_pluck ignores a tone this close without a clear 2F
};

/**
 * @brief How the toolhead rings when tapped: its fingerprint
 *
 * The tap is on the toolhead, with no belt plucked, so every line it rings is the
 * toolhead's own. A belt tone on one of them could be the toolhead ringing along, so
 * read_pluck counts a tone there only with a clear line at twice it.
 */
struct ToolheadPrint {
    std::vector<ToolheadLine> lines; ///< the main line, the one every good tap rang, first
    int good = 0;                    ///< taps that rang the main line
    int bad = 0;                     ///< taps that rang nothing, or rang another spot
    int soft = 0;                    ///< of the bad, taps that rang nothing

    [[nodiscard]] bool valid() const {
        return !lines.empty();
    }
    /// The toolhead rang nothing on kTapsNeeded taps: too stiff or too damped to ring
    /// by itself, so there is nothing to guard and plucks are read without a fingerprint.
    [[nodiscard]] bool stiff() const {
        return good == 0 && soft >= kTapsNeeded;
    }
};

/**
 * @brief The toolhead's own lines in one tap's ringing, strongest first
 *
 * Lines kStrongDb over the noise, up to five. A line with its own line at twice or
 * half it is a belt the tap set ringing, a line that does not die is a fan, and a
 * line far wider than its ring time allows is the tap's impulse: none of them is
 * learned.
 *
 * @param ringing The tap's ringing, onset already skipped, as read_pluck takes it
 * @param background As read_pluck's: learned for the same target and window length
 */
std::vector<ToolheadLine> tap_lines(const std::vector<AccelSample>& ringing, float sample_rate,
                                    float target_hz, const PluckBackground* background = nullptr);

/**
 * @brief The toolhead's fingerprint from several taps
 *
 * The main line is the one rung by the most taps; a tap that did not ring it was on
 * another spot. The fingerprint keeps the first kTapsNeeded good taps' lines that
 * two of them rang, each at its median frequency, its longest ring time, and its
 * widest guard.
 */
ToolheadPrint learn_toolhead(const std::vector<std::vector<AccelSample>>& taps, float sample_rate,
                             float target_hz, const PluckBackground* background = nullptr);

/**
 * @brief Read the belt tone from one pluck's ringing
 *
 * @param samples The ringing, onset already skipped
 * @param target_hz The tone the belt should ring at; the tone is looked for in
 *        target * [kToneBandLo, kToneBandHi]
 * @param background Learned for the same target and window length. Null: the
 *        spectrum's own running median (running_median_noise) stands in for the
 *        noise; a background of another grid gives no reading.
 * @param toolhead The toolhead's fingerprint. Near one of its lines a tone counts
 *        only with a clear 2F, and a 2F on one of its lines counts no more than
 *        the tone.
 *
 * How long each line rings settles the octave: the pick moves down to half when that
 * rings kHarmonicTauRatio longer than the pick, and up to twice when the pick dies
 * faster than twice it; a pick that dies faster than twice it with nowhere to move is
 * no belt's tone and gives no reading. When ring times can't tell, hints.prev_hz
 * settles a near tie.
 */
PluckReading read_pluck(const std::vector<AccelSample>& samples, float sample_rate, float target_hz,
                        const PluckBackground* background = nullptr,
                        const ToolheadPrint* toolhead = nullptr, const PluckHints& hints = {});

/// The band read_pluck computes for a target: the tone band and twice it, with a
/// margin for the self-noise median.
void pluck_spectrum_band(float target_hz, float* lo_hz, float* hi_hz);

} // namespace helix::calibration
