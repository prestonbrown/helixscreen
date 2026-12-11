// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "ams_types.h"
#include "printer_image_filament.h"

namespace helix {

/// Snapshot of backend global lane indices; mask label = global index + 1.
/// Absence is known without a material/color record. Occupied lanes need the
/// existing filament-info predicate so an unconfigured lane is not painted gray.
inline PrinterImageFilamentPalette printer_image_filament_palette(const AmsSystemInfo* info) {
    PrinterImageFilamentPalette palette{};
    if (!info)
        return palette;
    for (const auto& unit : info->units) {
        if (unit.absent)
            continue;
        for (const auto& slot : unit.slots) {
            if (slot.global_index < 0 || static_cast<size_t>(slot.global_index) >= palette.size() ||
                slot.status == SlotStatus::UNKNOWN)
                continue;
            if (slot.status == SlotStatus::EMPTY) {
                palette[slot.global_index] = {0, false, true};
            } else if (slot.has_filament_info()) {
                palette[slot.global_index] = {slot.color_rgb, true, true};
            }
        }
    }
    return palette;
}

} // namespace helix
