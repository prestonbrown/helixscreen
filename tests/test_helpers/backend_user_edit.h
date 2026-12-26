// tests/test_helpers/backend_user_edit.h
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A person's edit applied to a backend alone, with nothing filed on the lane.
#pragma once

#include "ams_backend.h"
#include "ams_types.h"

namespace helix::test {

/// Apply @p info to @p slot_index as a person's edit, through the backend alone.
///
/// Nothing reaches the lane: no Pending edit is filed and the slot is not
/// repainted, so a test that reads the lane back wants edit_slot_as_user()
/// (seeded_override.h) instead.
inline AmsError apply_edit(AmsBackend& backend, int slot_index, const SlotInfo& info) {
    return backend.apply_user_edit(slot_index, info);
}

/// @p original as the menu's Clear Spool commits it: nothing left of the filament.
inline SlotInfo funnel_cleared_copy(const SlotInfo& original) {
    SlotInfo cleared = original;
    cleared.material.clear();
    cleared.color_rgb = helix::kAmsDefaultSlotColor;
    cleared.color_name.clear();
    cleared.multi_color_hexes.clear();
    cleared.brand.clear();
    cleared.catalog_id.clear();
    cleared.product_name.clear();
    cleared.clear_spoolman_link();
    cleared.remaining_weight_g = -1;
    cleared.total_weight_g = -1;
    return cleared;
}

} // namespace helix::test
