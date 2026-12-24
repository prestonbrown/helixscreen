// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The guided measuring session for the skew ring: which spot to measure next, when to ask
// for another reading or for spots to be measured again, and what the set gives.
//
// Spots are numbered in measuring order: the four outsides (directions 1 to 4), then the
// four insides, so the caliper is turned over once. A spot takes two readings, and a third
// when the two are worth_repeating(). A full set with a doubtful reading asks once for spots
// to be measured again: both of a direction whose walls are odd, else the four of one side
// when the set contradicts itself.
//
// Pure: no LVGL, no network, no clock.

#include "json_fwd.h"
#include "skew_ring.h"

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace helix::skew_ring {

inline constexpr size_t kSpots = kDirections * kSides;
inline constexpr int kSessionFormatVersion = 1;
/// Readings a spot takes, and the most it takes when they are worth_repeating().
inline constexpr size_t kReadingsWanted = 2;
inline constexpr size_t kMostReadings = 3;

/// Why the current spot wants a reading beyond its first two, or wants them again.
enum class Another {
    None,
    Spread,        ///< its two readings are too far apart
    Contradiction, ///< the set contradicted itself and its side is measured again
    Walls,         ///< its direction's walls were odd and both its spots are measured again
};

class Session {
  public:
    /// @p ring_mm is one of kRingSizesMm.
    explicit Session(int ring_mm);

    /// A reading of the current spot. Anything but Ok is not stored. On a spot that is
    /// already full it starts the spot over. Filling the spot moves to the next one that
    /// is not full.
    ReadingCheck enter(double mm);
    /// Drop the current spot's readings.
    void clear();
    /// Move to a spot already reached; false, and no move, for any other.
    bool go_to(size_t index);
    bool back();
    bool forward();

    [[nodiscard]] int ring_mm() const {
        return readings_.ring_mm;
    }
    [[nodiscard]] size_t index() const {
        return index_;
    }
    [[nodiscard]] size_t count() const {
        return kSpots;
    }
    /// The furthest spot go_to() accepts.
    [[nodiscard]] size_t reached() const {
        return reached_;
    }
    [[nodiscard]] Direction direction() const;
    [[nodiscard]] Side side() const;
    [[nodiscard]] double nominal() const;
    /// The current spot's readings, in the order typed.
    [[nodiscard]] const std::vector<double>& readings() const;
    /// The current spot's readings from before the set was asked for again; empty otherwise.
    [[nodiscard]] const std::vector<double>& earlier_readings() const;
    /// How many more readings the current spot wants; 0 when it is full.
    [[nodiscard]] size_t wanted() const;
    [[nodiscard]] Another another() const;

    /// Every spot is full.
    [[nodiscard]] bool done() const;
    /// The solved set, once done().
    [[nodiscard]] std::optional<Result> result() const;
    /// The set was measured again and still contradicts itself, or one diagonal's walls are
    /// still odd: the print itself is uneven, and its skew is not to be trusted.
    [[nodiscard]] bool uneven() const;

    [[nodiscard]] nlohmann::json to_json() const;
    /// nullopt for another format version or anything malformed.
    [[nodiscard]] static std::optional<Session> from_json(const nlohmann::json& j);

  private:
    [[nodiscard]] Spot& spot(size_t index);
    [[nodiscard]] const Spot& spot(size_t index) const;
    void move_to(size_t index);
    void advance();
    /// Ask for the doubtful spots again when a full set has some for the first time.
    void settle();

    Readings readings_;
    /// Has a value once spots have been asked for again, which happens only once: the
    /// readings they had, and none for the other spots.
    std::optional<std::array<Spot, kSpots>> set_aside_;
    size_t index_ = 0;
    size_t reached_ = 0;
};

} // namespace helix::skew_ring
