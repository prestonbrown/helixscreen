// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The skew ring's print file. assets/skew_ring/ ships the ring's bare toolpath
// per ring size and nozzle, sliced ahead of time, centered on 0,0 and made for
// 1.75 mm filament (scripts/gen_skew_ring_toolpaths.py). This moves it to the
// middle of this printer's bed and wraps it in the printer's own start, end,
// temperatures and flow limit. No LVGL, no network. A toolpath is read and
// written one line at a time, so no copy of it is held here.

#include "skew_ring.h"
#include "tuning_test_print.h"

#include <functional>
#include <optional>
#include <string>
#include <string_view>

namespace helix::skew_ring {

/// The toolpath for a ring of @p ring_mm on this nozzle, as a path under the
/// data root (pass it to helix::asset_path()). nullopt when no shipped nozzle
/// is within 0.05 mm, or no ring of that size ships.
[[nodiscard]] std::optional<std::string> toolpath_asset(float nozzle_mm, int ring_mm);

/// What a toolpath's first line says about it.
struct ToolpathInfo {
    int ring_mm = 0;
    double nozzle_mm = 0.0;
    double first_layer_mm = 0.0;
    double layer_mm = 0.0;
    double line_width_mm = 0.0;
    double height_mm = 0.0;
    int layers = 0;
    int seconds = 0; ///< the slicer's estimate, before any flow limit
    double filament_mm = 0.0;
};

/// nullopt for a line that is not a complete toolpath header.
[[nodiscard]] std::optional<ToolpathInfo> parse_toolpath_info(std::string_view line);

/// Receives one line at a time, without its newline.
using LineSink = std::function<void(std::string_view)>;
/// Feeds a toolpath's lines to a sink; false when it could not be read whole.
using ToolpathLines = std::function<bool(const LineSink&)>;

/// The lines of a gzipped (or plain) toolpath file.
[[nodiscard]] ToolpathLines lines_of_file(std::string path);
/// The lines of toolpath text, which must outlive the result.
[[nodiscard]] ToolpathLines lines_of_text(std::string_view text);

struct PrintJob {
    tuning::MachineSetup machine;
    tuning::PrintArea bed;
    float max_flow_mm3_s = 0.0f; ///< 0: unknown, speeds stay as sliced
    int fan_percent = 100;       ///< of the speed the toolpath asks for
    /// The printer's acceleration, put back at the end; 0: unknown, and it is not. The print
    /// sets its own: at a fast printer's limit the first layer's short lines do not hold.
    double max_accel_mm_s2 = 0.0;
    /// The printer has [exclude_object]: the file names the ring's outline, so an adaptive
    /// mesh probes under the ring and not the whole bed.
    bool define_object = false;
    /// The printer has [skew_correction]: its correction is cleared, because
    /// the ring has to show the printer as it is.
    bool clear_skew = false;
    /// The tool (T<n>) whose filament prints the ring; nullopt prints what is loaded.
    std::optional<int> filament_tool;
    /// The tool for the letters, dots and pads; nullopt keeps the ring's filament.
    std::optional<int> marks_tool;
};

/// The name the file is uploaded and printed under.
[[nodiscard]] std::string upload_filename();

/// Writes the whole print file to @p out. False when the toolpath cannot be
/// read, has no header, or its ring does not fit the bed; whatever reached
/// @p out by then is not a print and must be discarded.
[[nodiscard]] bool assemble(const ToolpathLines& toolpath, const PrintJob& job,
                            const LineSink& out);

} // namespace helix::skew_ring
