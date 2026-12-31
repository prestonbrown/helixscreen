// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The pressure advance test print: a row of flat Vs, each printed at one pressure advance (K), with
// numbers in front of them. The user takes the V whose tip is sharp and filled: too little K bulges
// the tip, too much leaves gaps before it.
//
// The Vs print at the speed and acceleration the user's own outer walls do, since the best K
// depends on both. A frame holds their ends down, so a line that starts badly spoils no tip. K
// changes between two Vs while nothing is extruded.
//
// Pure: no LVGL, no network. docs/devel/PRESSURE_ADVANCE_TUNING.md.

#include "generated_test_print.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::pa_pattern {

using Range = tuning::ValueRange;
using PrintParams = tuning::GeneratedPrint;

inline constexpr int kMinVs = 5;
inline constexpr int kMaxVs = 21;
/// The Vs with a number in front of them: every fourth, from the first.
inline constexpr int kNumberEvery = 4;
/// What a direct drive extruder needs, whatever the filament but a soft one.
inline constexpr Range kDirectDriveRange{0.0, 0.05};
inline constexpr Range kBowdenRange{0.0, 1.0};
/// The highest K a range may reach.
inline constexpr double kHighestK = 2.0;

/// The step between two Vs that covers @p range with at most kMaxVs of them: 1, 2, 2.5 or 5 times
/// a power of ten, never under 0.0005.
[[nodiscard]] double step_for(const Range& range);

/// @p range with both ends on its own step, within 0 to kHighestK and wide enough for kMinVs.
[[nodiscard]] Range clamped(Range range);

/// The Vs' values, lowest first, both ends of the clamped range included.
[[nodiscard]] std::vector<double> values_over(const Range& range);

/// A value as the screen shows it: "0.0225".
[[nodiscard]] std::string value_text(double k);
/// The same on the plastic, as short as it stays clear: ".02", "0.4".
[[nodiscard]] std::string label_text(double k);

/// How the Vs' walls print: the user's outer walls, as far as the printer and the flow limit let
/// them.
struct Pace {
    double mm_s = 0.0;
    double accel_mm_s2 = 0.0; ///< see is_pattern_accel()
    /// Lower than the user's own walls, to stay within the flow limit.
    bool held_by_flow = false;
};
[[nodiscard]] Pace pace(const PrintParams& p);

/// Whether @p mm_s2 is an acceleration the test sets. It ends in 90, which tells it from a limit
/// the user set.
[[nodiscard]] bool is_pattern_accel(double mm_s2);

/// Where everything goes, gcode space. The Vs point to +X, their arms' ends on the frame's front
/// and back edge.
struct Layout {
    /// The frame's outer lines.
    double x_min = 0.0;
    double x_max = 0.0;
    double y_min = 0.0;
    double y_max = 0.0;
    double arm_mm = 0.0;
    double first_x = 0.0; ///< of the first V's first line, at its arms' ends
    double step_x = 0.0;  ///< from one V to the next
};
/// nullopt when the bed has no room for @p count Vs with arms long enough to judge.
[[nodiscard]] std::optional<Layout> layout(const PrintParams& p, size_t count);

/// nullopt when it does not fit, or @p values are not rising by one step.
[[nodiscard]] std::optional<tuning::PrintPlan> plan(const PrintParams& p,
                                                    const std::vector<double>& values);
/// The print file; empty where plan() has none.
[[nodiscard]] std::string generate_gcode(const PrintParams& p, const std::vector<double>& values);

/// The name the print uploads under; tuning::is_tuner_print() knows it.
[[nodiscard]] std::string upload_filename();

[[nodiscard]] bool is_plausible(double k);

} // namespace helix::pa_pattern
