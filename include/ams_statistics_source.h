// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_statistics_source.h
 * @brief Capabilities of a filament system that keeps statistics or pause deadlines
 *
 * Reached with AmsBackend::as<IAmsStatistics>() and as<IPauseDeadlines>(). A
 * backend without them keeps no statistics, and its pauses carry no countdown.
 */

#pragma once

#include "ams_error.h"
#include "ams_statistics.h"

#include <string>

namespace helix {

#if HELIX_HAS_AMS_STATISTICS
class IAmsStatistics {
  public:
    /// Lifetime statistics as the backend stores them; `available` is false until
    /// any have arrived.
    [[nodiscard]] virtual AmsStatistics get_statistics() const = 0;

    /// Ask for statistics the backend must fetch rather than receive (a database
    /// read); an EVENT_STATE_CHANGED follows when they arrive.
    virtual void refresh_statistics() {}

    /// Reset maintenance counter @p id, a MaintenanceCounter::id it published.
    virtual AmsError reset_counter(const std::string& id) = 0;

  protected:
    ~IAmsStatistics() = default;
};
#endif

#if HELIX_HAS_PAUSE_COUNTDOWN
class IPauseDeadlines {
  public:
    /// Time left on a pause's deadlines, read at the moment of the call; empty
    /// fields when nothing is counting.
    [[nodiscard]] virtual PauseCountdown get_pause_countdown() const = 0;

  protected:
    ~IPauseDeadlines() = default;
};
#endif

} // namespace helix
