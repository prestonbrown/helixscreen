// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_lane_empty_settle.h
 * @brief Capability of firmware that reports a lane empty for a moment when it
 *        is not: a lane must keep reading empty before its record hears of it
 *
 * Reached with AmsBackend::lane_empty_settle(). Only backends whose lane
 * record is the lane's only identity are asked (lane_record_is_only_identity()).
 * The tool changer implements it. Without it, or with a settle of 0, the first
 * frame that reads a lane empty empties it (AmsBackend::lane_emptied()).
 */

#pragma once

#include "ams_backend.h"

#include <cstdint>

namespace helix {

class ILaneEmptySettle {
  public:
    /// How long a lane must keep reading empty, with Klipper ready, before
    /// AmsBackend::lane_emptied() runs for it. 0: no settle.
    [[nodiscard]] virtual uint32_t lane_empty_settle_ms() const = 0;

    /// Note the spool @p slot_index's record names at its empty edge, for
    /// lane_holds_another_spool(). An edit that assigns the lane another spool
    /// inside the settle replaces the note.
    virtual void remember_lane_spool(int slot_index) = 0;

    /// Whether the filament the firmware states in @p slot_index, refilled
    /// inside the settle, is another spool than the noted one: another colour
    /// or material. False when either side names no colour and material.
    [[nodiscard]] virtual bool lane_holds_another_spool(int slot_index) const = 0;

  protected:
    ~ILaneEmptySettle() = default;
};

/// @p backend's lane-empty settle where it asks for one (above 0), else nullptr.
[[nodiscard]] inline ILaneEmptySettle* active_lane_empty_settle(AmsBackend* backend) {
    ILaneEmptySettle* settle = backend != nullptr ? backend->lane_empty_settle() : nullptr;
    return settle != nullptr && settle->lane_empty_settle_ms() > 0 ? settle : nullptr;
}

} // namespace helix
