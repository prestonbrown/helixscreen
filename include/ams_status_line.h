// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "lvgl.h" // lv_tr()

#include <spdlog/fmt/fmt.h>

#include <optional>
#include <string>

/**
 * @file ams_status_line.h
 * @brief Pieces of the filament system's status line (AmsState::ams_action_detail).
 */
namespace helix {

/// What the status line says with no operation running, ahead of the print's state: that the
/// selector is not homed. Empty while the unit refuses commands (@p unit_refused), whose reason
/// the hint under the actions already gives and which leaves the selector unhomed anyway.
[[nodiscard]] inline std::string idle_system_note(bool unit_refused,
                                                  std::optional<bool> selector_homed) {
    if (!unit_refused && selector_homed == false) {
        return lv_tr("Selector not homed");
    }
    return {};
}

/// @p detail followed by how much of the bowden holds filament, "Loading  412 / 550 mm";
/// @p detail alone without a reading.
[[nodiscard]] inline std::string
with_bowden_travel(const std::string& detail,
                   const std::optional<AmsSystemInfo::BowdenTravel>& travel) {
    if (!travel) {
        return detail;
    }
    return detail + "  " +
           fmt::format(fmt::runtime(lv_tr("{} / {} mm")), travel->filled_mm, travel->length_mm);
}

} // namespace helix
