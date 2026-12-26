// SPDX-License-Identifier: GPL-3.0-or-later

#include "skew_ring_print.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>

namespace helix::skew_ring {

std::optional<std::string> toolpath_asset(float nozzle_mm, int ring_mm) {
    const auto* nozzle = toolpath::nozzle_for(kModel, nozzle_mm);
    if (!nozzle ||
        std::find(kRingSizesMm.begin(), kRingSizesMm.end(), ring_mm) == kRingSizesMm.end()) {
        return std::nullopt;
    }
    return fmt::format("assets/skew_ring/ring_{}_n{}.gcode.gz", ring_mm, nozzle->tag);
}

std::string upload_filename() {
    return std::string(tuning::kSkewRingFilePrefix) + ".gcode";
}

} // namespace helix::skew_ring
