// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_firmware_spool_link.h
 * @brief Capability of a filament system whose firmware holds each lane's Spoolman spool id
 *        beside a lane record HelixScreen writes
 *
 * Reached with AmsBackend::as<IFirmwareSpoolLink>(). The firmware states only the id, so AmsState
 * looks the spool up and commits it as the lane's link. The Snapmaker U1 implements it for the
 * Extended Firmware's SpoolLink.
 */

#pragma once

#include <optional>

namespace helix {

class IFirmwareSpoolLink {
  public:
    /// The Spoolman spool the lane's link should become because the firmware names it there, or
    /// nullopt while the link agrees, the firmware names none, or an edit is on its way to it.
    [[nodiscard]] virtual std::optional<int> firmware_spool_to_link(int slot_index) const = 0;

  protected:
    ~IFirmwareSpoolLink() = default;
};

} // namespace helix
