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
            // set() refuses an index past kMaxSlots: no mask can label it.
            if (slot.global_index < 0 || slot.status == SlotStatus::UNKNOWN)
                continue;
            const auto index = static_cast<size_t>(slot.global_index);
            if (slot.status == SlotStatus::EMPTY) {
                palette.set(index, {0, false, true});
            } else if (slot.has_filament_info()) {
                palette.set(index, {slot.color_rgb, true, true});
            }
        }
    }
    return palette;
}

} // namespace helix
