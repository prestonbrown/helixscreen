// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_lane_empty_settle.h
 * @brief Capability of firmware that reports a lane empty for a moment when it
 *        is not: a lane must keep reading empty before its record hears of it
 *
 * Reached with AmsBackend::as<ILaneEmptySettle>(). Only backends whose lane
 * record is the lane's only identity are asked (lane_record_is_only_identity()).
 * The tool changer implements it. Without it, or with a settle of 0, the first
 * frame that reads a lane empty empties it (AmsBackend::lane_emptied()).
 */

#pragma once

#include "ams_capability.h"

#include <cstdint>
#include <optional>

namespace helix {

class ILaneEmptySettle {
  public:
    /// How long a lane must keep reading empty, with Klipper ready, before
    /// AmsBackend::lane_emptied() runs for it. 0: no settle.
    [[nodiscard]] virtual uint32_t lane_empty_settle_ms() const = 0;

    /// A lane that held filament reads empty and starts its settle: what
    /// belongs to the spool alone goes now, since the next spool can go in
    /// before the settle ends.
    virtual void lane_reads_empty(int slot_index) = 0;

    /// Note the spool @p slot_index's record names now, for
    /// lane_holds_another_spool(): at the empty edge, and as Klipper leaves
    /// ready.
    virtual void remember_lane_spool(int slot_index) = 0;

    /// Whether the filament the firmware states in @p slot_index is another
    /// spool than the one remember_lane_spool() noted: a refill inside the
    /// settle, or one made while Klipper was down. nullopt until the firmware
    /// states the lane after that note; false when either side names no
    /// colour and material.
    [[nodiscard]] virtual std::optional<bool> lane_holds_another_spool(int slot_index) const = 0;

  protected:
    ~ILaneEmptySettle() = default;
};

/// @p host's lane-empty settle where it asks for one (above 0), else nullptr.
[[nodiscard]] inline ILaneEmptySettle* active_lane_empty_settle(const AmsCapabilityHost* host) {
    ILaneEmptySettle* settle = host != nullptr ? host->as<ILaneEmptySettle>() : nullptr;
    return settle != nullptr && settle->lane_empty_settle_ms() > 0 ? settle : nullptr;
}

} // namespace helix
