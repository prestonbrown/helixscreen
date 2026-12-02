// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_lane_full_eject.h
 * @brief Capability of a filament system that can eject a lane's strand out of its unit
 *
 * Reached with AmsBackend::as<ILaneFullEject>(). AFC implements it with
 * `LANE_UNLOAD LANE=<lane> FULL=1`, on the units whose status says they take it.
 */

#pragma once

#include "ams_error.h"

namespace helix {

class ILaneFullEject {
  public:
    /**
     * @brief Whether this lane can be ejected out of its unit, not just unloaded
     *
     * AmsBackend::eject_lane() on some units is an unstage: the strand goes back
     * to where the unit keeps it ready to load, still gripped by the unit's drive
     * gears. eject_lane_full() instead backs the strand past those gears so the
     * user can pull it out by hand, to swap or dry the spool. A per-lane, live
     * answer: it follows what the firmware says each unit supports.
     */
    [[nodiscard]] virtual bool supports_full_eject(int slot_index) const = 0;

    /**
     * @brief Eject a lane's strand out of its unit, past the drive gears (async)
     *
     * Refused (NOT_SUPPORTED) for a lane supports_full_eject() answers false for.
     *
     * @return AmsError indicating if the operation was started
     */
    virtual AmsError eject_lane_full(int slot_index) = 0;

  protected:
    ~ILaneFullEject() = default;
};

} // namespace helix
