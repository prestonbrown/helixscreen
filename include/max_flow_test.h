// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The max flow test print: one layer of flat patches side by side, each printed at one steady
// flow, with that flow printed on a tab joined to it. The user takes the highest patch without
// gaps, which is the most this hotend melts of this material at this temperature.
//
// Each flow is held for a whole patch, so nothing has to be measured. The patches print from the
// lowest flow up, each after its own labeled tab: an extruder that gives up spoils no lower patch,
// and a print stopped there holds everything up to it. The tab prints at a safe flow, so every
// patch starts from the same melt.
//
// Pure: no LVGL, no network. docs/devel/MAX_VOLUMETRIC_FLOW.md.

#include "tuning_test_print.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::flow_test {

/// The acceleration the patches print with, unless the printer's own is lower. Pressure advance
/// stays as the printer has it: a print cut short would leave a changed one behind.
/// Not a round number: ToolpathAccelLimit tells it from a limit the user set.
inline constexpr double kAccelMmS2 = 4990.0;

inline constexpr int kPatches = 8;
/// The highest flow of a range is at least this many times the lowest.
inline constexpr double kMinReach = 1.2;

/// The flows a test covers, from its first patch to its last.
struct Range {
    double low = 0.0;
    double high = 0.0;
};

/// The range to test a hotend with that is thought to melt @p limit_mm3_s: from a little under it
/// to twice it, since stock limits are careful, or less far when it was @p measured.
[[nodiscard]] Range range_around(double limit_mm3_s, bool measured);

/// @p range within what the test takes: @p ceiling_mm3_s at most, and kMinReach wide. A range too
/// narrow keeps its low end when it can.
[[nodiscard]] Range clamped(Range range, double ceiling_mm3_s);

/// The patches' flows, lowest first, each larger than the one before it by the same factor, both
/// ends included. Whole numbers from 10 up, tenths below; two that round alike are one patch.
/// Empty when the range leaves nothing between its ends to test.
[[nodiscard]] std::vector<double> flows_over(const Range& range);

/// "22" or "3.5": a flow as the plastic and the screen both show it.
[[nodiscard]] std::string flow_text(double mm3_s);

/// Everything the generator needs. Coordinates are gcode space.
struct PrintParams : tuning::MachineSetup {
    /// Where the patches and the prime line may go (tuning::printable_area()).
    tuning::PrintArea area{0.0f, 220.0f, 0.0f, 220.0f};
    float nozzle_diameter_mm = 0.4f;
    float filament_diameter_mm = 1.75f;
    /// The flow known to be safe: the tabs, the labels and the prime line print within it.
    double safe_flow_mm3_s = 8.0;
    /// The start macro already purged: no prime line of our own.
    bool skip_prime = false;
    /// The tool (T<n>) whose filament prints the test; nullopt prints what is loaded. With one,
    /// the caller ends the file with toolpath::tool_usage().
    std::optional<int> filament_tool;
    /// The printer's acceleration, put back at the end; 0: unknown, and the file sets none.
    double max_accel_mm_s2 = 0.0;
};

/// The height and width of the patches' lines. As thick and wide as the nozzle lays flat, so a
/// high flow needs only a moderate speed.
[[nodiscard]] double layer_height_mm(const PrintParams& p);
[[nodiscard]] double line_width_mm(const PrintParams& p);

/// The speed that extrudes @p mm3_s with these lines.
[[nodiscard]] double speed_for(const PrintParams& p, double mm3_s);

/// The most a patch can show on this printer: its lines reach the speed for more neither under
/// @p max_velocity_mm_s (0: unknown) nor within the shortest patch at p's acceleration.
[[nodiscard]] double flow_ceiling(const PrintParams& p, double max_velocity_mm_s);

/// One patch and its tab, gcode space. The tab is in front of the patch and shares its width.
struct Patch {
    double flow = 0.0;
    double x_min = 0.0;
    double x_max = 0.0;
    double tab_y_min = 0.0;
    double y_min = 0.0; ///< where the tab ends and the patch begins
    double y_max = 0.0;
};

/// Where each of @p flows goes: lowest at the back left, rising to the right, then the front
/// row. nullopt when the bed has no room for patches large enough to judge.
[[nodiscard]] std::optional<std::vector<Patch>> layout(const PrintParams& p,
                                                       const std::vector<double>& flows);

/// Rough wall-clock for the print itself, heat-up excluded.
[[nodiscard]] int estimate_print_seconds(const PrintParams& p, const std::vector<Patch>& patches);
/// The filament it takes, mm.
[[nodiscard]] double filament_mm(const PrintParams& p, const std::vector<Patch>& patches);

/// How long the first tab and patch take: a print that extruded for less left nothing to judge.
[[nodiscard]] int first_patch_seconds(const PrintParams& p, const std::vector<Patch>& patches);

/// The name the print uploads under; tuning::is_tuner_print() knows it.
[[nodiscard]] std::string upload_filename();

[[nodiscard]] std::string generate_gcode(const PrintParams& p, const std::vector<Patch>& patches);

} // namespace helix::flow_test
