// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_active_spool_switcher.h
 * @brief Capability of a backend that hears who switches Moonraker's active spool
 *
 * Reached with AmsBackend::as<IActiveSpoolSwitcherReport>(). Every subscription
 * backend implements it from the status frames it reads.
 */

#pragma once

namespace helix {

class IActiveSpoolSwitcherReport {
  public:
    /// Whether a `lane_status` or `lane_tags <name>` object reports that its publisher
    /// switches the active spool (Lane Status Spec §6.3). False until one says so.
    [[nodiscard]] virtual bool component_switches_active_spool() const = 0;

  protected:
    ~IActiveSpoolSwitcherReport() = default;
};

} // namespace helix
