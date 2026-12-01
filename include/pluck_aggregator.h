// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <vector>

/**
 * @file pluck_aggregator.h
 * @brief One belt's reading from a series of plucks
 *
 * After Chordata's analyse (github.com/HydrateFrequently/Chordata, chordata_belts.py;
 * GPL-3.0-or-later). One pluck can be wrong in ways it cannot see itself: a double
 * knock reads as a clear tone, a pluck rings on another stretch of belt, the other
 * belt rings along. The series shows it: the reading is the average of the latest
 * plucks that agree, and plucks far from the rest are left out.
 */

namespace helix::calibration {

enum class SeriesVerdict {
    AGAIN,  ///< fewer than kMinGood plucks to go on: pluck again
    GOOD,   ///< the plucks agree: a reading
    SPREAD, ///< more than one pluck strays beyond kSpreadHz: no reading
    SPANS,  ///< the plucks fall in no majority group and span beyond kSpanShare: no reading
};

/// Why a pluck the engine accepted is left out of the reading.
enum class SeriesDrop {
    NONE,
    OTHER_BELT, ///< within kOtherGuardHz of the other belt, away from this one's plucks
    APART,      ///< beyond kSpanShare of the group most plucks agree in
    STRAY,      ///< the one pluck beyond kSpreadHz of the rest
    EARLIER,    ///< older than the plucks the reading is made of (kConsidered, kUseLast)
};

struct SeriesReading {
    SeriesVerdict verdict = SeriesVerdict::AGAIN;
    /// Mean of the plucks used; 0 unless verdict is GOOD.
    float frequency_hz = 0.0f;
    size_t used = 0;
    /// One per add(), in order: why that pluck is left out, or NONE when it is used
    /// (or, short of GOOD, still in the running).
    std::vector<SeriesDrop> drops;
};

class PluckAggregator {
  public:
    /// Fewer plucks than this to go on: no reading.
    static constexpr size_t kMinGood = 3;
    /// The plucks used all lie within this of their median.
    static constexpr float kSpreadHz = 1.0f;
    /// A pluck this share away from the group most plucks agree in rang on another
    /// stretch of belt.
    static constexpr float kSpanShare = 0.05f;
    /// A pluck this close to the other belt's reading is that belt ringing along...
    static constexpr float kOtherGuardHz = 1.0f;
    /// ...when it is also this far from this belt's own plucks.
    static constexpr float kOtherApartHz = 1.5f;
    /// The reading averages at most this many of the latest agreeing plucks: a belt
    /// just tensioned still settles over its first seconds.
    static constexpr size_t kUseLast = 5;
    /// The series looks only at this many of the latest plucks, so plucks from before
    /// a belt settled never hold its reading back: room for one stray among them.
    static constexpr size_t kConsidered = kUseLast + 1;

    /// Record a pluck the engine read clearly. Non-positive values are ignored.
    void add(float frequency_hz);
    /// The other belt's reading, 0 for none.
    void set_other_belt(float frequency_hz) {
        other_hz_ = frequency_hz;
    }

    void reset();

    [[nodiscard]] size_t count() const {
        return samples_.size();
    }
    [[nodiscard]] SeriesReading reading() const;
    /// Median of every pluck recorded, or 0 if none has been.
    [[nodiscard]] float median() const;

  private:
    std::vector<float> samples_;
    float other_hz_ = 0.0f;
};

} // namespace helix::calibration
