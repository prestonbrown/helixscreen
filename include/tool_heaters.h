// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Tools that share one extruder motor and each heat with a heater of their own.
//
// A Klipper extruder normally owns its heater, so "extruder2" names the motor, the
// heater and the nozzle at once. A machine that swaps only the nozzle has one motor
// for several tools: every tool names the same extruder, and that extruder borrows
// the heater of whichever nozzle is picked up. There the nozzle is told apart by its
// heater. This module is the ONLY place that knows which machines those are, what
// their heaters are called and how the printer says which one is borrowed now.
// ToolState and PrinterTemperatureState ask it and never name a vendor.
//
// Adding a machine means adding one Provider to the table in tool_heaters.cpp - no
// call site changes.

#include "json_fwd.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class PrinterDiscovery;
}

namespace helix::tool_heaters {

/// One tool's own Klipper objects.
struct ToolHeater {
    std::string heater; ///< Whole object name, which is also the nozzle's key everywhere
    std::string fan;    ///< Part fan that cools for this tool, or empty
    std::string motor;  ///< The Klipper extruder that pushes filament for this tool
};

/// How the connected printer heats its tools. Empty on every printer whose tools
/// each have an extruder of their own.
struct Layout {
    /// The extruder that borrows a heater. Klipper reports it as toolhead.extruder
    /// for every tool that uses it.
    std::string shared_extruder;
    /// In the order of PrinterDiscovery::tool_names().
    std::vector<ToolHeater> tools;
    /// Lowest nozzle temperature HelixScreen extrudes at here, whatever the config
    /// allows. 0 leaves the config's min_extrude_temp alone to decide.
    int min_extrude_c = 0;

    [[nodiscard]] bool empty() const {
        return tools.empty();
    }
};

/// Sovol M1D: a fixed head plus a dock of nozzles that one extruder motor feeds. The one
/// test for the machine's hardware; helix::toolchanger_addon asks it too.
[[nodiscard]] bool is_sovol_m1d(const PrinterDiscovery& hw);

/// The layout of the printer @p hw describes.
[[nodiscard]] Layout resolve(const PrinterDiscovery& hw);

/// Klipper objects the borrowed heater is read from.
[[nodiscard]] std::vector<std::string> required_status_objects(const PrinterDiscovery& hw);

/// fan_gcode() for this printer: the command that sets @p fan itself, also where the firmware
/// swaps the part fans to follow its tool map. Empty where fan_gcode() is.
[[nodiscard]] std::string fan_command(const PrinterDiscovery& hw, const std::string& fan,
                                      double speed_percent);

/// The heater the shared extruder holds in @p status: empty when it says none is
/// picked up, nullopt when the frame says nothing about it.
[[nodiscard]] std::optional<std::string> borrowed_heater(const Layout& layout,
                                                         const nlohmann::json& status);

} // namespace helix::tool_heaters
