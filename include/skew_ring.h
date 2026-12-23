// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The skew ring: a printed octagonal ring measured with a caliper across its flats, in
// four directions, outside and inside. Those eight lengths separate three errors:
//   - skew: the two diagonals differ. The printer's own, whatever the material.
//   - shrinkage: every length is off by the same percentage. The material's.
//   - wall offset: outsides read long and insides short by the same amount. Flow and
//     line width.
//
// Pure: no LVGL, no I/O.

#include "tuning_test_print.h"

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

namespace helix::skew_ring {

/// Across the flats, outside to inside: the ring's wall takes 12 mm on each side.
inline constexpr double kWallsMm = 24.0;
/// The stop tabs reach 6 mm past the flats on each side.
inline constexpr double kTabsMm = 12.0;

/// The rings that ship, by outside length, largest first: a longer ring shows a smaller
/// skew, and 112 mm still leaves a 150 mm caliper room.
inline constexpr std::array<int, 2> kRingSizesMm{112, 92};

/// The largest ring that fits @p area with its tabs; nullopt when none does.
[[nodiscard]] std::optional<int> pick_ring(const tuning::PrintArea& area);

/// The directions in the order the ring's dots number them, seen from the front of the bed.
enum class Direction : size_t { LeftRight = 0, RightBack, FrontBack, LeftBack };
inline constexpr size_t kDirections = 4;

enum class Side : size_t { Outside = 0, Inside };
inline constexpr size_t kSides = 2;

/// The caliper readings of one spot. The middle one counts, so one slip does no harm.
struct Spot {
    std::vector<double> readings_mm;
};

struct Readings {
    int ring_mm = kRingSizesMm[0];
    std::array<std::array<Spot, kSides>, kDirections> spots;

    [[nodiscard]] Spot& at(Direction d, Side s) {
        return spots[static_cast<size_t>(d)][static_cast<size_t>(s)];
    }
    [[nodiscard]] const Spot& at(Direction d, Side s) const {
        return spots[static_cast<size_t>(d)][static_cast<size_t>(s)];
    }
};

/// What a spot measures on a perfect ring.
[[nodiscard]] double nominal_mm(int ring_mm, Side side);

/// A reading further than this from nominal is the wrong spot, jaw or ring, not an error
/// a print has.
inline constexpr double kPlausiblePercent = 3.0;
[[nodiscard]] bool plausible(int ring_mm, Side side, double reading_mm);

/// What a typed reading looks like, so a refusal can say what went wrong.
enum class ReadingCheck {
    Ok,
    Inches,     ///< the caliper shows inches
    OtherJaws,  ///< the ring's other side: inside for outside, or the reverse
    OtherRing,  ///< the same side of another shipped ring
    Implausible ///< none of those: a typing slip, or a caliper that is not zeroed
};
[[nodiscard]] ReadingCheck check_reading(int ring_mm, Side side, double reading_mm);

/// Readings of one spot further apart than this are worth taking again. Provisional, until
/// more rings have been measured.
inline constexpr double kSpreadMm = 0.10;
[[nodiscard]] bool worth_repeating(const Spot& spot);

struct Result {
    /// Klipper's xy_skew: how far X shifts per mm of Y. Positive leans the back to the right.
    double skew = 0.0;
    /// One standard deviation of @c skew, from how well the readings repeat.
    double skew_error = 0.0;
    /// Printed length over nominal, as Orca's filament_shrink counts it (0.995 is 99.5%).
    double scale_x = 1.0;
    double scale_y = 1.0;
    /// Added to an outside length and taken off an inside one.
    double wall_offset_mm = 0.0;
    /// How far the readings contradict each other, as a share of the length. Skew, axis
    /// scales and wall offset leave the diagonals' average equal to that of the straight
    /// directions, so what is left between the two is reading error.
    double mismatch = 0.0;
    /// The side whose own readings contradict each other more: the one to measure again.
    Side doubtful = Side::Outside;
    /// The direction whose wall is not like the others', if one is: a string or a blob under
    /// a jaw, or a caliper held askew.
    std::optional<Direction> odd_walls;

    [[nodiscard]] double scale() const {
        return (scale_x + scale_y) / 2.0;
    }
};

/// A direction's wall offset this far from the middle one of the other three is odd. Every
/// flat is printed with the same walls, so it is the reading that is off: by about 0.15 mm,
/// outside or inside. Provisional, until more rings have been measured.
inline constexpr double kMaxWallDifferenceMm = 0.075;

/// Over this the readings contradict each other by about as much as the skew a printer
/// has, so the spots are measured again. Provisional, until more rings have been measured.
inline constexpr double kMaxMismatch = 0.0008;
[[nodiscard]] bool consistent(const Result& result);

/// The standard deviation assumed for one reading when no spot has a repeat.
inline constexpr double kAssumedReadingSdMm = 0.05;
/// Repeats that happen to agree do not make a hand-held caliper better than this.
inline constexpr double kMinReadingSdMm = 0.02;

/// The skew is more than twice its own uncertainty and the readings are consistent():
/// enough to save.
[[nodiscard]] bool skew_established(const Result& result);

/// nullopt while a spot has no reading, or its middle one is not plausible.
[[nodiscard]] std::optional<Result> solve(const Readings& readings);

/// A ring printed as it is and one turned 90 degrees on the bed, each read by its own
/// markings. Turning flips the printer's skew on the ring, and nothing else's.
struct TurnedCheck {
    double printer_skew = 0.0;
    double other = 0.0; ///< from the caliper or the print, not the printer's axes
};
[[nodiscard]] TurnedCheck compare_turned(const Result& normal, const Result& turned);

} // namespace helix::skew_ring
