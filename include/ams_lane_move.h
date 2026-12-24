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
     * @param on_done Runs once the firmware has answered or the request has failed, on
     *        any thread, with whether the lane may have moved. False means it did not:
     *        the firmware refused the command. True means it may have: AFC can also log a
     *        refusal without failing the command, and a timeout or lost connection says
     *        nothing about a move already started. Not called when the move is not sent.
     * @return AmsError indicating whether the move was sent
     */
    virtual AmsError move_lane(int slot_index, float distance_mm,
                               std::function<void(bool moved)> on_done = nullptr) = 0;

    /**
     * @brief Whether a strand pushed in by hand at @p slot_index is carried to the
     *        lane's load sensor by jogging the lane
     *
     * True for a lane that senses nothing at its entry and whose drive turns for a
     * jog. False where a jog moves nothing, or where the lane has no load sensor
     * for a feed to stop at.
     */
    [[nodiscard]] virtual bool lane_hand_feedable(int /*slot_index*/) const {
        return false;
    }

    /// How far the lane's load sensor sits from its hub, when the firmware says.
    /// nullopt when unknown or not a positive distance.
    [[nodiscard]] virtual std::optional<float> lane_hub_distance_mm(int /*slot_index*/) const {
        return std::nullopt;
    }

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
