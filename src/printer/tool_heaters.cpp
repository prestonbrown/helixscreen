// SPDX-License-Identifier: GPL-3.0-or-later

#include "tool_heaters.h"

#include "core/text_io.h"
#include "fan_gcode.h"
#include "json_utils.h"
#include "klipper_extruder_naming.h"
#include "printer_discovery.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>

#include "hv/json.hpp"

namespace helix::tool_heaters {
namespace {

/// One machine family whose tools share an extruder.
struct Provider {
    const char* name;
    /// Whether this printer is that machine.
    bool (*detect)(const PrinterDiscovery& hw);
    const char* shared_extruder;
    /// The heater and fan of the tool with this number.
    ToolHeater (*tool)(int number);
    /// Layout::min_extrude_c.
    int min_extrude_c;
    /// Added to SET_FAN_SPEED where the printer wraps that command in a macro that can send it
    /// to another tool's fan, so it reaches the fan it names.
    const char* exact_fan_param;
};

bool has_object(const PrinterDiscovery& hw, std::string_view name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

// Sovol M1D: T0 is a fixed head on the first carriage. T1-T6 are nozzles in a dock
// that the second carriage picks up, all driven by [flexible_extruder]. Each nozzle
// heats with its own [heater_generic Nozzle_<n>], also while docked.
constexpr const char* kM1dExtruder = "flexible_extruder";

ToolHeater m1d_tool(int number) {
    if (number == 0) {
        return {"extruder", "fan_generic fan0", "extruder"};
    }
    return {"heater_generic Nozzle_" + std::to_string(number), "fan_generic fan1", kM1dExtruder};
}

// Sovol's stock config sets min_extrude_temp 0, so Klipper itself would drive a cold nozzle.
// Klipper's own default stands in.
constexpr int kM1dMinExtrudeC = 170;

const std::array<Provider, 1> kProviders = {{
    {"Sovol M1D", is_sovol_m1d, kM1dExtruder, m1d_tool, kM1dMinExtrudeC, " MAP=0"},
}};

const Provider* match(const PrinterDiscovery& hw) {
    for (const Provider& provider : kProviders) {
        if (provider.detect(hw)) {
            return &provider;
        }
    }
    return nullptr;
}

} // namespace

bool is_sovol_m1d(const PrinterDiscovery& hw) {
    return has_object(hw, "nozzle_changer") && has_object(hw, kM1dExtruder) &&
           has_object(hw, "heater_generic Nozzle_1");
}

Layout resolve(const PrinterDiscovery& hw) {
    const Provider* provider = match(hw);
    if (!provider) {
        return {};
    }
    Layout layout;
    layout.shared_extruder = provider->shared_extruder;
    layout.min_extrude_c = provider->min_extrude_c;
    for (const std::string& name : hw.tool_names()) {
        const auto number = name.size() > 1 && name.front() == 'T'
                                ? helix::text_io::parse_leading<int>(name.substr(1))
                                : std::nullopt;
        ToolHeater tool = number ? provider->tool(*number) : ToolHeater{};
        if (tool.heater.empty() || !has_object(hw, tool.heater)) {
            // A tool this table cannot place would heat some other tool's nozzle.
            spdlog::warn("[ToolHeaters] {}: tool '{}' has no known heater ('{}' not found), so "
                         "no tool gets one of its own",
                         provider->name, name, tool.heater);
            return {};
        }
        layout.tools.push_back(std::move(tool));
    }
    return layout;
}

std::vector<std::string> required_status_objects(const PrinterDiscovery& hw) {
    const Provider* provider = match(hw);
    return provider ? std::vector<std::string>{provider->shared_extruder}
                    : std::vector<std::string>{};
}

std::string fan_command(const PrinterDiscovery& hw, const std::string& fan, double speed_percent) {
    std::string gcode = fan_gcode(fan, speed_percent);
    const Provider* provider = match(hw);
    if (provider && hw.has_macro("SET_FAN_SPEED") && gcode.rfind("SET_FAN_SPEED ", 0) == 0) {
        gcode += provider->exact_fan_param;
    }
    return gcode;
}

std::optional<std::string> borrowed_heater(const Layout& layout, const nlohmann::json& status) {
    if (layout.empty()) {
        return std::nullopt;
    }
    const auto* extruder = json_util::find_member(status, layout.shared_extruder);
    if (!extruder) {
        return std::nullopt;
    }
    const auto bound = json_util::read_field<std::string>(*extruder, "bound_heater");
    if (!bound) {
        return std::nullopt;
    }
    for (const ToolHeater& tool : layout.tools) {
        if (heater_short_name(tool.heater) == heater_short_name(*bound)) {
            return tool.heater;
        }
    }
    return std::string();
}

} // namespace helix::tool_heaters
