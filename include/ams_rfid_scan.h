// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_rfid_scan.h
 * @brief Capability of a filament system that can read a lane's spool tag on request
 *
 * Reached with AmsBackend::as<IRfidScan>(). AFC implements it with AFC_RFID_SCAN,
 * one command for every lane that has a reader. On those lanes the slot menu's
 * Scan Spool Tag runs it, ahead of a printer-wide tag reader's scan.
 */

#pragma once

#include "ams_error.h"

#include <optional>

namespace helix {

class IRfidScan {
  public:
    /**
     * @brief Whether @p slot has a tag reader, and whether a scan can run now
     *
     * @note Implementations take the backend's own `mutex_`; callers must NOT hold it.
     * @return nullopt where the slot has no reader; false while a scan is refused
     *         (a read that moves the spool, on a lane loaded to its head); true when ready.
     */
    [[nodiscard]] virtual std::optional<bool> rfid_scan_ready(int slot) const = 0;

    /// Read @p slot's spool tag again; the result arrives as the lane's spool data.
    virtual AmsError scan_rfid_tag(int slot) = 0;

  protected:
    ~IRfidScan() = default;
};

} // namespace helix
