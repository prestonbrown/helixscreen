// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_load_material.h
 * @brief A backend whose load must be told the material
 *
 * Reached with AmsBackend::as<ILoadMaterial>(). INDX implements it for the
 * Suite, which models a tool's heater from the material its load states.
 */

#pragma once

#include "ams_error.h"
#include "ams_types.h"

namespace helix {

class ILoadMaterial {
  public:
    /// Whether a load of @p slot_index is refused until the lane names a material.
    [[nodiscard]] virtual bool load_needs_material(int slot_index) const = 0;

    /// Record the material of @p info on the lane as what is about to be loaded.
    /// Nothing is written to firmware: the load itself states the material.
    virtual AmsError name_load_material(int slot_index, const SlotInfo& info) = 0;

  protected:
    ~ILoadMaterial() = default;
};

} // namespace helix
