// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_load_sensor_place.h
 * @brief Capability of a filament system whose lane load sensors may stand at the hub
 *
 * Reached with AmsBackend::as<ILoadSensorPlace>(). A backend without it has each lane's load
 * sensor where the lane leaves its unit. AFC implements it for its ACE units, whose lanes have
 * no load switch: AFC reads `load` as the lane staged at the hub.
 */

#pragma once

namespace helix {

class ILoadSensorPlace {
  public:
    /**
     * @brief Whether @p slot_index's load sensor stands at its hub's inlet
     *
     * A lane whose load sensor reads there has its filament parked just short of the hub: the
     * path fills its run up to the hub's inlet and no further.
     */
    [[nodiscard]] virtual bool load_sensor_at_hub(int slot_index) const = 0;

  protected:
    ~ILoadSensorPlace() = default;
};

} // namespace helix
