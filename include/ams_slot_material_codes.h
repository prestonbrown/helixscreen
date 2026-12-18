// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_slot_material_codes.h
 * @brief Capability of a filament system whose firmware holds a slot's material
 *        only as a code from its own list
 *
 * Reached with AmsBackend::as<ISlotMaterialCodes>(). The CFS implements it: a
 * material the box has no code for lives only in the lane record, and the box's
 * runout refill, which pairs slots by code, leaves that slot out.
 */

#pragma once

namespace helix {

class ISlotMaterialCodes {
  public:
    /// Whether the firmware holds no material for @p slot although the lane
    /// names one, because no code exists for it.
    [[nodiscard]] virtual bool firmware_lacks_slot_material(int slot) const = 0;

  protected:
    ~ISlotMaterialCodes() = default;
};

} // namespace helix
