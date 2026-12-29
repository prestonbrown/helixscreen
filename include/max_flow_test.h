// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The max flow test print: one layer of flat patches side by side, each printed at one steady
// flow, with that flow printed on a tab joined to it. The user takes the highest patch without
// gaps, which is the most this hotend melts of this material at this temperature.
//
// Each flow is held for a whole patch, so nothing has to be measured, and the patches do not
// print in order of flow, so a nozzle that slowly warms or cools does not look like a limit.
//
// Pure: no LVGL, no network. docs/devel/MAX_VOLUMETRIC_FLOW.md.

#include "tuning_test_print.h"

#include <optional>
#include <string>
#include <vector>

namespace helix::flow_test {

inline constexpr int kPatches = 8;
/// Each patch of the wide test melts this much more than the one before it.
inline constexpr double kWideFactor = 1.3;

/// The wide test's flows for a hotend thought to melt @p start_mm3_s, lowest first: from a
/// little under it to several times it. Whole numbers from 10 up, tenths below. A flow over
/// @p ceiling_mm3_s is left out (0: no ceiling), and so is one that rounds to the flow before it.
[[nodiscard]] std::vector<double> wide_flows(double start_mm3_s, double ceiling_mm3_s);

/// The fine test's flows, evenly spaced from the wide test's last clean flow to its first bad
/// one, both included. Empty when the two leave nothing between them to test.
[[nodiscard]] std::vector<double> fine_flows(double clean_mm3_s, double bad_mm3_s);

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
    /// Turns pressure advance off for the patches, and puts it back. A change of speed at the
    /// end of a line would otherwise push the extruder past the flow the patch tests. Both or
    /// neither: without a value to put back, the file leaves pressure advance alone.
    std::string advance_off_gcode;
    std::string advance_restore_gcode;
    /// The printer's acceleration, put back at the end; 0: unknown, and the file sets none.
    double max_accel_mm_s2 = 0.0;
};

/// The height and width of the patches' lines. As thick and wide as the nozzle lays flat, so a
/// high flow needs only a moderate speed.
[[nodiscard]] double layer_height_mm(const PrintParams& p);
[[nodiscard]] double line_width_mm(const PrintParams& p);

/// The speed that extrudes @p mm3_s with these lines.
[[nodiscard]] double speed_for(const PrintParams& p, double mm3_s);

/// One patch and its tab, gcode space. The tab is in front of the patch and shares its width.
struct Patch {
    double flow = 0.0;
    double x_min = 0.0;
    double x_max = 0.0;
    double tab_y_min = 0.0;
    double y_min = 0.0; ///< where the tab ends and the patch begins
    double y_max = 0.0;
    int order = 0; ///< 1-based: when it prints
};

/// Where each of @p flows goes: lowest at the back left, rising to the right, then the front
/// row. nullopt when the bed has no room for patches large enough to judge.
[[nodiscard]] std::optional<std::vector<Patch>> layout(const PrintParams& p,
                                                       const std::vector<double>& flows);

/// Rough wall-clock for the print itself, heat-up excluded.
[[nodiscard]] int estimate_print_seconds(const PrintParams& p, const std::vector<Patch>& patches);
/// The filament it takes, mm.
[[nodiscard]] double filament_mm(const PrintParams& p, const std::vector<Patch>& patches);

/// The name the print uploads under; tuning::is_tuner_print() knows it.
[[nodiscard]] std::string upload_filename();

[[nodiscard]] std::string generate_gcode(const PrintParams& p, const std::vector<Patch>& patches);

} // namespace helix::flow_test
