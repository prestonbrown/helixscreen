// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_loaded_lane_key.h
 * @brief Capability of a filament system whose firmware status names the lane it has loaded
 *
 * Reached with AmsBackend::as<ILoadedLaneKey>(). The lane pressure advance companion
 * (moonraker-plugin/klippy/helix_lane_pa_providers.py) reads that status field inside Klipper
 * and keys the job's rows by it, so the app writes each row under the same name. A backend
 * whose status names no loaded lane does not implement it, and its lanes get no rows.
 */

#pragma once

#include <string>

namespace helix {

class ILoadedLaneKey {
  public:
    /// What the status names the lane at @p slot by while it is loaded, the lane feeding
    /// G-code tool @p tool (-1 for none); empty when that lane has no such name.
    [[nodiscard]] virtual std::string loaded_lane_key(int slot, int tool) const = 0;

  protected:
    ~ILoadedLaneKey() = default;
};

} // namespace helix
