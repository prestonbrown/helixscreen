// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_runout_reload.h
 * @brief Capability of a filament system whose heads differ in how a runout is
 *        reloaded: by Resume, by a Load, or by the user's hand
 *
 * Reached with AmsBackend::as<IRunoutReload>(). The Snapmaker U1 implements it,
 * and MultiACE through it. Without it every head answers as
 * AmsBackend::recovers_filament_on_resume() does.
 */

#pragma once

namespace helix {

/// How a head that ran out gets its next filament.
enum class RunoutReload {
    OnResume, ///< Resume loads it from its lane
    Load,     ///< The user loads it, then resumes
    ByHand,   ///< The user pushes filament into the head, then resumes
};

class IRunoutReload {
  public:
    /// How @p head is reloaded after a runout.
    /// @note Implementations take the backend's own `mutex_`; callers must NOT hold it.
    [[nodiscard]] virtual RunoutReload runout_reload(int head) const = 0;

    /// @p head's feeder holds a spool put in since the head was last loaded, so a
    /// runout there has new filament waiting rather than a stuck sensor.
    [[nodiscard]] virtual bool feeder_refilled(int head) const = 0;

  protected:
    ~IRunoutReload() = default;
};

} // namespace helix
