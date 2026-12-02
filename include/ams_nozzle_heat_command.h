// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_nozzle_heat_command.h
 * @brief Capability of a filament system that heats the nozzle with its own command
 *
 * Reached with AmsBackend::as<INozzleHeatCommand>(). A system whose heat command
 * applies its own heater rules, which a bare SET_HEATER_TEMPERATURE skips,
 * answers here; TemperatureController asks before every nozzle target. INDX
 * implements it with the INDX Suite's heat action.
 */

#pragma once

#include <optional>
#include <string>

namespace helix {

class INozzleHeatCommand {
  public:
    /**
     * @brief The system's own line that gives nozzle heater @p heater a target
     *
     * nullopt sends the plain heater target. An empty string means the
     * system's command could not be built: nothing is sent.
     */
    [[nodiscard]] virtual std::optional<std::string> nozzle_target_gcode(const std::string& heater,
                                                                         double celsius) const = 0;

  protected:
    ~INozzleHeatCommand() = default;
};

} // namespace helix
