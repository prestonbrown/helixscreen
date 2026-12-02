// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_lane_move.h
 * @brief Capability of a filament system that can jog one lane's filament by a distance
 *
 * Reached with AmsBackend::as<ILaneMove>(). AFC implements it with LANE_MOVE, which it
 * allows while a print is paused. The hub-blocked recovery dialog uses it to work a
 * strand out of a shared hub while the print waits.
 */

#pragma once

#include "ams_error.h"

#include <functional>
#include <optional>

namespace helix {

class ILaneMove {
  public:
    /**
     * @brief Move a lane's filament along its path by @p distance_mm
     *
     * Positive feeds toward the toolhead, negative retracts toward the spool. Only
     * the lane's own motor turns; the toolhead does not move.
     *
     * @param slot_index Lane to move (0-based)
     * @param distance_mm Distance in millimeters, nonzero
     * @param on_done Runs once the firmware has finished or refused the move, on
     *        any thread; not called when the move is not sent
     * @return AmsError indicating whether the move was sent
     */
    virtual AmsError move_lane(int slot_index, float distance_mm,
                               std::function<void()> on_done = nullptr) = 0;

    /// The most a recovery jog may move a lane, net, in either direction: about
    /// the distance the firmware itself backs a strand out of the hub.
    [[nodiscard]] virtual float jog_travel_limit_mm(int slot_index) const = 0;

    /**
     * @brief Whether a load of @p slot_index has finished
     *
     * The lane sits in its toolhead and the filament system is idle with no fault
     * on it. A load that fails leaves this false.
     */
    [[nodiscard]] virtual bool load_completed(int slot_index) const = 0;

    /**
     * @brief Whether the hub @p slot_index loads through reads filament now
     *
     * The live reading a jog watches to know when a hub is clear. nullopt when the
     * lane loads through no hub, or the hub has no sensor reading.
     */
    [[nodiscard]] virtual std::optional<bool> hub_holds_filament(int slot_index) const = 0;

  protected:
    ~ILaneMove() = default;
};

} // namespace helix
