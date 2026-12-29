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

#include "json_fwd.h"

#include <string>
#include <vector>

namespace helix {

class IActiveSpoolSwitcherReport {
  public:
    /// Whether a `lane_status` or `lane_tags <name>` object reports that its publisher
    /// switches the active spool (Lane Status Spec §6.3). False until one says so.
    [[nodiscard]] virtual bool component_switches_active_spool() const = 0;

    /// A discovery listed @p printer_objects: what an object no longer there said is
    /// forgotten. A lost connection forgets nothing, so nothing is sent on a reconnect
    /// before the first status arrives. Main thread.
    virtual void retain_switchers(const std::vector<std::string>& printer_objects) = 0;

    /// @p whole_status carries every subscribed field of each object it names: a source
    /// whose object lacks the key no longer says it switches the spool. Main thread.
    virtual void drop_unstated_switchers(const nlohmann::json& whole_status) = 0;

  protected:
    ~IActiveSpoolSwitcherReport() = default;
};

} // namespace helix
