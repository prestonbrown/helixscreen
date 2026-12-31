// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The wall speed test print: a hollow spaceship of six bands, each with its outer wall at one
// speed and that speed engraved on the front, which prints slowly so the numbers come out sharp.
// Belt teeth and motor steps leave fine vertical lines at some speeds; the user marks the bands
// that show none on the other sides. Those run at 0, 30, 45, 90, 135 and 150 degrees: each turns
// the motors at its own pair of speeds, so a line that only some directions show has a side to show
// on. Notches in the base count the sides, to tell which one shows it.
//
// Every band layer takes the same time, so cooling looks the same on every band: the inner walls
// make up for the outer wall's speed. Pressure advance stays as the printer has it: a print cut
// short would leave a changed one behind.
//
// Pure: no LVGL, no network. docs/devel/WALL_SPEED_TEST.md.

#include "generated_test_print.h"
#include "json_fwd.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::wall_test {

/// The acceleration of every band, unless the printer's own is lower.
/// Not a round number: ToolpathAccelLimit tells it from a limit the user set.
inline constexpr double kAccelMmS2 = 7990.0;

inline constexpr int kBands = 6;
/// The length of a side; the front is longer.
inline constexpr double kFaceMm = 25.0;
inline constexpr double kBaseMm = 3.0;
inline constexpr double kBandMm = 6.0;

using Range = tuning::ValueRange;
/// What is tested until the user sets a range, as far as the ceiling allows.
inline constexpr Range kDefaultRange{100.0, 250.0};

/// The slowest band a range may start at, and how far its ends stay apart.
inline constexpr double kSlowestMmS = 10.0;
inline constexpr double kMinSpanMmS = 15.0;

/// The fastest band this printer prints at its label, whole mm/s, and what holds it there.
struct Ceiling {
    enum class Cause { Flow, Velocity, Acceleration };
    double speed = 0.0;
    Cause cause = Cause::Acceleration;
};
[[nodiscard]] Ceiling speed_ceiling(const tuning::GeneratedPrint& p);

/// @p range in whole mm/s within what the test takes: @p ceiling at most, and kMinSpanMmS wide
/// where the ceiling leaves room for it.
[[nodiscard]] Range clamped(Range range, double ceiling);

/// The bands' speeds, bottom to top: kBands whole numbers, evenly spaced over @p range, both ends
/// included. Empty when the range has no room for that many.
[[nodiscard]] std::vector<double> speeds_over(const Range& range);

/// Whether the part, its brim and the prime line fit with the part centered in the print area.
[[nodiscard]] bool fits(const tuning::GeneratedPrint& p);

/// nullopt when it does not fit, there are not kBands rising speeds, or a band could not print
/// at its label.
[[nodiscard]] std::optional<tuning::PrintPlan> plan(const tuning::GeneratedPrint& p,
                                                    const std::vector<double>& speeds);
/// The print file; empty where plan() has none.
[[nodiscard]] std::string generate_gcode(const tuning::GeneratedPrint& p,
                                         const std::vector<double>& speeds);

/// The name the print uploads under; tuning::is_tuner_print() knows it.
[[nodiscard]] std::string upload_filename();

/// What the user saw, as slicer profiles read it.
struct Result {
    std::string date; ///< "YYYY-MM-DD", empty when unknown
    std::string material;
    /// The clean speed that looked best; nullopt when none was clean.
    std::optional<double> best;
    /// The speeds that were not clean, neighbors as one range.
    std::vector<Range> avoid;
    std::vector<double> speeds;
    std::vector<double> clean;
};

/// @p clean says of each of the rising @p speeds whether its band looked clean, @p best which of
/// them looked best.
[[nodiscard]] Result judge(const std::vector<double>& speeds, const std::vector<bool>& clean,
                           std::optional<size_t> best);

[[nodiscard]] nlohmann::json to_json(const Result& r);
/// Anyone on the network can write the stored result, so a wrong type, an implausible speed or a
/// list too long is dropped. nullopt when neither a best speed nor one to avoid is left.
[[nodiscard]] std::optional<Result> from_json(const nlohmann::json& doc);

/// Whether @p mm_s can be a printed wall's speed.
[[nodiscard]] bool is_plausible(double mm_s);

} // namespace helix::wall_test
