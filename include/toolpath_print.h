// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// A print file made from a shipped toolpath: the bare moves of a part, one asset per
// nozzle, sliced ahead of time, centered on 0,0 and made for 1.75 mm filament
// (scripts/toolpath_assets.py). This moves it to the middle of this printer's bed and
// wraps it in the printer's own start, end, temperatures and flow limit. No LVGL, no
// network. A toolpath is read and written one line at a time, so no copy of it is held
// here.

#include "tuning_test_print.h"

#include <array>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace helix::toolpath {

/// A nozzle a toolpath is sliced for, and how its asset's name spells it.
struct Nozzle {
    float mm = 0.0f;
    const char* tag = nullptr; ///< null: an unused entry
};

/// A part that ships as toolpaths.
struct Model {
    std::string_view kind;   ///< of its toolpaths' header line: "; helix-<kind> ..."
    std::string_view title;  ///< named in the print file
    std::string_view object; ///< its name for [exclude_object]
    double margin_mm = 0.0;  ///< what it takes of the bed in X and Y beyond its size
    std::array<Nozzle, 4> nozzles{};
};

/// The entry for this nozzle; null when none of @p model is within 0.05 mm of it.
[[nodiscard]] const Nozzle* nozzle_for(const Model& model, float nozzle_mm);

/// Whether a part of @p size_mm has room on @p bed.
[[nodiscard]] bool fits(const Model& model, int size_mm, const tuning::PrintArea& bed);

/// What a toolpath's first line says about it.
struct ToolpathInfo {
    int size_mm = 0;
    double nozzle_mm = 0.0;
    double first_layer_mm = 0.0;
    double layer_mm = 0.0;
    double line_width_mm = 0.0;
    double height_mm = 0.0;
    int layers = 0;
    int seconds = 0; ///< the slicer's estimate, before any flow limit
    double filament_mm = 0.0;
};

/// nullopt for a line that is not a complete toolpath header of @p model.
[[nodiscard]] std::optional<ToolpathInfo> parse_toolpath_info(const Model& model,
                                                              std::string_view line);
/// The header of a toolpath file, without reading the rest.
[[nodiscard]] std::optional<ToolpathInfo> toolpath_info(const Model& model,
                                                        const std::string& path);

/// Receives one line at a time, without its newline.
using LineSink = std::function<void(std::string_view)>;
/// Feeds a toolpath's lines to a sink; false when it could not be read whole.
using ToolpathLines = std::function<bool(const LineSink&)>;

/// The lines of a gzipped (or plain) toolpath file.
/// Shipped toolpaths are gzipped but named .toolpath: Android's packager unpacks and renames *.gz.
[[nodiscard]] ToolpathLines lines_of_file(std::string path);
/// The lines of toolpath text, which must outlive the result.
[[nodiscard]] ToolpathLines lines_of_text(std::string_view text);

/// The flow the shipped toolpaths are sliced at; assemble() scales it to the print's
/// (MachineSetup::flow_ratio). scripts/toolpath_assets.py refuses any other.
inline constexpr double kSlicedFlowRatio = 0.98;

struct PrintJob {
    tuning::MachineSetup machine;
    tuning::PrintArea bed;
    float max_flow_mm3_s = 0.0f; ///< 0: unknown, speeds stay as sliced
    int fan_percent = 100;       ///< of the speed the toolpath asks for
    /// The printer's acceleration, put back at the end; 0: unknown, and it is not. The print
    /// sets its own: at a fast printer's limit the first layer's short lines do not hold.
    double max_accel_mm_s2 = 0.0;
    /// The printer has [exclude_object]: the file names the part's outline, so an adaptive
    /// mesh probes under the part and not the whole bed.
    bool define_object = false;
    /// Clear the printer's skew correction, for a part that has to show the printer as it is.
    bool clear_skew = false;
    /// The tool (T<n>) whose filament prints the part; nullopt prints what is loaded.
    std::optional<int> filament_tool;
    /// The tool for the part's markings; nullopt keeps the part's filament.
    std::optional<int> marks_tool;
    /// The flow of that tool's filament; the machine's is the part's.
    double marks_flow_ratio = kSlicedFlowRatio;
};

/// The acceleration of every tall test print's first layer: its short lines hold at any speed the
/// printer has.
inline constexpr double kFirstLayerAccelMmS2 = 500.0;

/// Whether @p accel is a limit the print file sets for its own moves, so a printer that
/// reports it may still hold one a cut-short print left behind.
[[nodiscard]] bool is_print_accel(double accel);

/// What each tool uses, as a slicer's footer lists it: one value per tool from T0. A filament
/// box reads it from the end of the file and refuses to map tools the file does not list.
/// Writes nothing for a print of what is loaded.
void tool_usage(const PrintJob& job, double body_mm, double marks_mm, const LineSink& out);

/// Writes the whole print file to @p out. False when the toolpath cannot be
/// read, has no header, or its part does not fit the bed; whatever reached
/// @p out by then is not a print and must be discarded.
[[nodiscard]] bool assemble(const Model& model, const ToolpathLines& toolpath, const PrintJob& job,
                            const LineSink& out);

} // namespace helix::toolpath
