// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "belt_tension_types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

/**
 * @file pluck_onsets.h
 * @brief Where plucks start in a live accelerometer stream
 *
 * After Chordata's find_plucks (github.com/HydrateFrequently/Chordata,
 * chordata_belts.py; GPL-3.0-or-later): the level in the band the belts ring in
 * jumps up. It is judged against the band level of a quiet recording, never an
 * absolute level, so a stiff or a loose sensor mount counts the same.
 *
 * Streaming: samples arrive in batches, and an onset is reported once the samples
 * a little past it have arrived (kOnsetBackS), with its position in the stream.
 */

namespace helix::calibration {

/// The band whose level is watched: where belt tones and twice them ring.
inline constexpr float kOnsetBandLoHz = 25.0f;
inline constexpr float kOnsetBandHiHz = 500.0f;
/// The band level is smoothed over this long.
inline constexpr float kOnsetSmoothS = 0.01f;
/// An onset: the level is this many times what it was kOnsetBackS earlier...
inline constexpr float kOnsetRise = 3.0f;
inline constexpr float kOnsetBackS = 0.04f;
/// ...and this many times the quiet band level...
inline constexpr float kOnsetOverBase = 5.0f;
/// ...and at least this share of the loudest level heard, so a soft pluck among loud
/// ones (-30 dB) is still found while the ringing of a loud one is not.
inline constexpr float kOnsetOfLoudest = 0.03f;
/// No new onset this soon after one: a pluck's own ringing never counts as a second.
inline constexpr float kOnsetDeadS = 0.45f;

class PluckOnsets {
  public:
    explicit PluckOnsets(float sample_rate_hz);

    /// Learn the quiet band level (its 10th percentile) from a recording with nothing
    /// plucked. Without one, the stream's own first second stands in.
    void learn_base(const std::vector<AccelSample>& quiet);

    /**
     * @brief Consume samples
     * @return onsets found, each as the index of its sample in the whole stream
     *         (counting every sample pushed since construction or reset())
     */
    std::vector<uint64_t> push(const std::vector<AccelSample>& samples);

    /// Samples pushed so far.
    [[nodiscard]] uint64_t position() const {
        return pos_;
    }
    [[nodiscard]] float base() const {
        return base_;
    }
    /// Most samples an onset is reported after it: the rise is judged kOnsetBackS on,
    /// and the onset placed up to kOnsetBackS before that.
    [[nodiscard]] uint64_t report_delay() const;

    /// Forget the stream (a gap in it), keeping the learned base. No onset is
    /// taken in the dead time after it.
    void reset();

  private:
    struct Biquad {
        float b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
        float z1 = 0, z2 = 0;
        float step(float x);
    };
    /// Band-pass per axis: a high-pass at the band's bottom, a low-pass at its top.
    struct Axis {
        Biquad hp, lp;
        float offset = 0.0f;
        bool primed = false;
    };

    float level(const AccelSample& s);
    void configure();

    float rate_;
    std::array<Axis, 3> axes_{};
    size_t smooth_n_;
    std::deque<float> smooth_;
    double smooth_sum_ = 0.0;
    /// Smoothed band level per sample, from env_start_ on.
    std::deque<float> env_;
    uint64_t env_start_ = 0;
    uint64_t pos_ = 0;
    float base_ = 0.0f;
    bool base_learned_ = false;
    std::vector<float> first_second_;
    float loudest_ = 0.0f;
    /// Next sample that may hold a candidate (after the dead time).
    uint64_t next_ = 0;
};

} // namespace helix::calibration
