// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lane_apply.h"

#include "filament_slot_override.h"

#include <algorithm>

namespace helix::ams {

SlotStatus narrow_status(SlotStatus backend_status, bool present) {
    if (!present) {
        return SlotStatus::EMPTY;
    }
    if (backend_status == SlotStatus::EMPTY || backend_status == SlotStatus::UNKNOWN) {
        return SlotStatus::AVAILABLE;
    }
    return backend_status;
}

void apply_resolved(SlotInfo& slot, const ResolvedLane& resolved) {
    // A field no source observed is not written. The backend built this struct
    // out of what its firmware actually says, and several backends report
    // values the lane model has no producer for at all - Snapmaker's
    // print_task_config material and brand, a tool changer's tool name, a
    // weight the consumption tracker keeps. Writing an unobserved field would
    // replace those with blanks nobody stated.
    if (resolved.present.has_value()) {
        slot.status = narrow_status(slot.status, *resolved.present);
    }

    if (resolved.color_rgb.has_value())
        slot.color_rgb = *resolved.color_rgb;
    if (resolved.multi_color_hexes.has_value())
        slot.multi_color_hexes = *resolved.multi_color_hexes;
    if (resolved.color_mode.has_value())
        slot.color_mode = *resolved.color_mode;
    if (resolved.translucent.has_value())
        slot.translucent = *resolved.translucent;
    if (resolved.color_name.has_value())
        slot.color_name = *resolved.color_name;
    if (resolved.material.has_value())
        slot.material = *resolved.material;
    if (resolved.brand.has_value())
        slot.brand = *resolved.brand;
    if (resolved.spool_name.has_value())
        slot.spool_name = *resolved.spool_name;
    if (resolved.catalog_id.has_value())
        slot.catalog_id = *resolved.catalog_id;
    if (resolved.product_name.has_value())
        slot.product_name = *resolved.product_name;
    if (resolved.spoolman_id.has_value())
        slot.spoolman_id = *resolved.spoolman_id;
    if (resolved.local_spool_id.has_value())
        slot.local_spool_id = *resolved.local_spool_id;
    if (resolved.spoolman_filament_id.has_value())
        slot.spoolman_filament_id = *resolved.spoolman_filament_id;
    if (resolved.spoolman_vendor_id.has_value())
        slot.spoolman_vendor_id = *resolved.spoolman_vendor_id;
    if (resolved.spoolman_orca_filament_id.has_value())
        slot.spoolman_orca_filament_id = *resolved.spoolman_orca_filament_id;
    if (resolved.pressure_advance.has_value())
        slot.pressure_advance = *resolved.pressure_advance;
    if (resolved.pressure_advance_nozzle_mm.has_value())
        slot.pressure_advance_nozzle_mm = *resolved.pressure_advance_nozzle_mm;
    if (resolved.pressure_advance_source.has_value())
        slot.pressure_advance_source = *resolved.pressure_advance_source;
    if (resolved.remaining_weight_g.has_value())
        slot.remaining_weight_g = *resolved.remaining_weight_g;
    if (resolved.total_weight_g.has_value())
        slot.total_weight_g = *resolved.total_weight_g;
}

void copy_resolver_owned_identity(SlotInfo& dst, const SlotInfo& src) {
    SlotInfo::identity_fields(dst) = SlotInfo::identity_fields(src);
}

void blank_slot_filament(SlotInfo& slot, const KeptOnClear& kept) {
    // Every member of SlotInfo, in order. A member added there breaks this
    // binding: give it a line below, or list it with the ones a clear leaves.
    auto& [slot_index, global_index, status, motion, color_name, color_rgb, multi_color_hexes,
           color_mode, translucent, material, brand, catalog_id, product_name, nozzle_temp_min,
           nozzle_temp_max, bed_temp, nozzle_temp_recommended, material_required, mapped_tool,
           lane_tools, extruder_name, spoolman_id, spoolman_filament_id, spoolman_vendor_id,
           spoolman_orca_filament_id, local_spool_id, spool_name, remaining_weight_g,
           total_weight_g, pressure_advance, pressure_advance_nozzle_mm, pressure_advance_source,
           endless_spool_group, error, remaining_length_m, scanned_color_rgb, scanned_td,
           scanned_time, environment, drying_state] = slot;

    // The machine's own readings and wiring, which outlive a spool's identity.
    (void)slot_index, (void)global_index, (void)status, (void)motion, (void)material_required;
    (void)mapped_tool, (void)lane_tools, (void)extruder_name, (void)endless_spool_group;
    (void)error, (void)remaining_length_m, (void)scanned_color_rgb, (void)scanned_td;
    (void)scanned_time, (void)environment, (void)drying_state;

    catalog_id.clear();
    product_name.clear();
    spool_name.clear();
    spoolman_filament_id = 0;
    spoolman_vendor_id = 0;
    spoolman_orca_filament_id.clear();
    pressure_advance.reset();
    pressure_advance_nozzle_mm.reset();
    pressure_advance_source.clear();

    if (!kept.spool_id) {
        spoolman_id = 0;
        local_spool_id = 0;
    }
    if (!kept.material) {
        material.clear();
    }
    if (!kept.color) {
        color_rgb = kept.unset_color;
    }
    if (!kept.color_name) {
        color_name.clear();
    }
    if (!kept.color_list) {
        multi_color_hexes.clear();
        color_mode.clear();
    }
    if (!kept.translucency) {
        translucent = false;
    }
    if (!kept.brand) {
        brand.clear();
    }
    if (!kept.remaining_weight) {
        remaining_weight_g = -1.0f;
    }
    if (!kept.total_weight) {
        total_weight_g = -1.0f;
    }
    if (!kept.temperatures) {
        nozzle_temp_min = 0;
        nozzle_temp_max = 0;
        nozzle_temp_recommended = 0;
        bed_temp = 0;
    }
}

void clear_lane_only_identity(SlotInfo& slot, const FilamentSlotOverride* ovr) {
    // Firmware and the vendor caches can state what is kept here, and a frame
    // silent about it leaves the last value standing.
    blank_slot_filament(slot, KeptOnClear{.color_name = true,
                                          .color_list = true,
                                          .translucency = true,
                                          .remaining_weight = true,
                                          .total_weight = true,
                                          .spool_id = true});
    if (ovr == nullptr) {
        return;
    }
    // A field the override record carries is restated from it, not kept from
    // the struct: the struct's copy may be a record that has since been
    // dropped, and the override is the surviving statement of that value.
    slot.brand = ovr->brand;
    slot.spool_name = ovr->spool_name;
    slot.catalog_id = ovr->catalog_id;
    slot.product_name = ovr->product_name;
    slot.spoolman_filament_id = std::max(0, ovr->spoolman_filament_id);
    slot.spoolman_vendor_id = std::max(0, ovr->spoolman_vendor_id);
    slot.spoolman_orca_filament_id = ovr->spoolman_orca_filament_id;
    if (ovr->pressure_advance.has_value()) {
        slot.pressure_advance = ovr->pressure_advance;
        slot.pressure_advance_nozzle_mm = ovr->pressure_advance_nozzle_mm;
        slot.pressure_advance_source = ovr->pressure_advance_source;
    }
}

ResolvedLane resolved_lane(LaneId lane) {
    return resolve(lane_sources(lane));
}

} // namespace helix::ams
