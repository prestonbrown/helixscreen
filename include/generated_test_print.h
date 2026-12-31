// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// What the test prints HelixScreen writes itself (max_flow_test.h, wall_speed_test.h) share: what
// they need to know about the printer, how such a file opens and closes, and the digits that label
// the plastic. Pure: no LVGL, no network.

#include "tuning_test_print.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix::tuning {

/// The first and last value a test covers, one of them per labeled piece.
struct ValueRange {
    double low = 0.0;
    double high = 0.0;
};

/// Everything a generator needs. Coordinates are gcode space.
struct GeneratedPrint : MachineSetup {
    /// Where the part and the prime line may go (printable_area()).
    PrintArea area{0.0f, 220.0f, 0.0f, 220.0f};
    float nozzle_diameter_mm = 0.4f;
    float filament_diameter_mm = 1.75f;
    /// The flow known to be safe: labels and the prime line print within it.
    double safe_flow_mm3_s = 8.0;
    /// The flow limit in use; 0: none.
    double max_flow_mm3_s = 0.0;
    /// The tool (T<n>) whose filament prints the test; nullopt prints what is loaded. With one,
    /// the caller ends the file with toolpath::tool_usage().
    std::optional<int> filament_tool;
    /// The printer's acceleration, put back at the end; 0: unknown, and the file sets none.
    double max_accel_mm_s2 = 0.0;
    /// The printer's max_velocity; 0: unknown.
    double max_velocity_mm_s = 0.0;
    /// The part fan's speed for this material (fan_percent_for()).
    int fan_percent = 100;
    /// What the user's slicer prints outer walls at; 0: unknown.
    double outer_wall_mm_s = 0.0;
    double outer_wall_accel_mm_s2 = 0.0;
    /// The pressure advance to put back at the end; nullopt: unknown, and the file changes none.
    std::optional<double> pressure_advance;
};

/// What a screen tells about a print before it starts, and when its result can be read.
struct PrintPlan {
    int seconds = 0; ///< heat-up excluded
    double filament_mm = 0.0;
    /// How long the first piece takes, for a test whose print cut short is worth judging once
    /// that piece is laid. nullopt: only a complete print is.
    std::optional<int> first_piece_seconds;
};

/// Kept clear along the front edge for the prime line, or a start macro's own.
inline constexpr double kFrontRoomMm = 9.0;

/// What a file says about itself in its first lines.
struct FileInfo {
    const char* title = "";
    int seconds = 0;
    int layers = 1;
    double layer_mm = 0.2;
    double height_mm = 0.2;
    double filament_mm = 0.0;
};

/// The line that sets @p wanted, or the printer's own acceleration when that is lower. Empty while
/// the printer's is unknown: there would be none to put back.
[[nodiscard]] std::string accel_line(const GeneratedPrint& p, double wanted);

/// The start of the file up to its part (open_test_print()), and whether the nozzle is retracted.
struct Opening {
    std::string text;
    bool retracted = false;
};
[[nodiscard]] Opening opening(const GeneratedPrint& p, const FileInfo& info);
/// Starts the line after the last labeled piece.
inline constexpr const char* kPiecesEnd = "; pieces end";

/// Everything after the part: retract, lift to @p lift_z_mm, the printer's own acceleration again
/// and the end of the print.
[[nodiscard]] std::string closing(const GeneratedPrint& p, double lift_z_mm);

// Labels

using Point = std::pair<double, double>;
using Stroke = std::vector<Point>;

/// A character's width as a part of its height.
inline constexpr double kCharWidth = 0.55;

[[nodiscard]] double text_width(std::string_view text, double height);
/// Appends the strokes of @p text (digits and a point) with its lower left corner at (x, y).
void add_text(std::vector<Stroke>& out, std::string_view text, double x, double y, double height);
[[nodiscard]] double stroke_length(const Stroke& s);

/// @p text (digits and a point) on the bare plate in front of the part's edge at @p edge_y,
/// centered between @p x_min and @p x_max: @p height tall, or as tall as it fits. @p w is the width
/// of its lines and of the part's. Every digit hangs on the part by a leg, so both come off as one
/// piece.
[[nodiscard]] std::vector<Stroke> hanging_text(std::string_view text, double x_min, double x_max,
                                               double edge_y, double height, double w);
/// What hanging_text() needs in front of the edge besides the text's height.
[[nodiscard]] double hanging_text_room(double w);
/// How wide hanging_text() is at @p height, its outer lines included.
[[nodiscard]] double hanging_text_width(std::string_view text, double height, double w);

} // namespace helix::tuning
