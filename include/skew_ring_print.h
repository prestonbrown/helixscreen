// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The skew ring as a shipped toolpath: assets/skew_ring/ has one per ring size and nozzle
// (scripts/gen_skew_ring_toolpaths.py). toolpath_print.h makes the print file.

#include "skew_ring.h"
#include "toolpath_print.h"

#include <optional>
#include <string>

namespace helix::skew_ring {

inline constexpr toolpath::Model kModel{
    "skew-ring", "Skew Calibration", "skew_ring", kTabsMm, {{{0.4f, "04"}, {0.6f, "06"}}}};

/// The toolpath for a ring of @p ring_mm on this nozzle, as a path under the
/// data root (pass it to helix::asset_path()). nullopt when no ring of that size
/// ships for the nozzle.
[[nodiscard]] std::optional<std::string> toolpath_asset(float nozzle_mm, int ring_mm);

/// The name the file is uploaded and printed under.
[[nodiscard]] std::string upload_filename();

} // namespace helix::skew_ring
