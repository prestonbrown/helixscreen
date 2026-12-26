// SPDX-License-Identifier: GPL-3.0-or-later

#include "tool_heaters.h"

#include "core/text_io.h"
#include "json_utils.h"
#include "printer_discovery.h"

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
};

bool has_object(const PrinterDiscovery& hw, std::string_view name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

// Sovol M1D: T0 is a fixed head on the first carriage. T1-T6 are nozzles in a dock
// that the second carriage picks up, all driven by [flexible_extruder]. Each nozzle
// heats with its own [heater_generic Nozzle_<n>], also while docked.
constexpr const char* kM1dExtruder = "flexible_extruder";

bool m1d_detect(const PrinterDiscovery& hw) {
    return has_object(hw, "nozzle_changer") && has_object(hw, kM1dExtruder) &&
           has_object(hw, "heater_generic Nozzle_1");
}

ToolHeater m1d_tool(int number) {
    if (number == 0) {
        return {"extruder", "fan_generic fan0"};
    }
    return {"heater_generic Nozzle_" + std::to_string(number), "fan_generic fan1"};
}

const std::array<Provider, 1> kProviders = {{
    {"Sovol M1D", m1d_detect, kM1dExtruder, m1d_tool},
}};

const Provider* match(const PrinterDiscovery& hw) {
    for (const Provider& provider : kProviders) {
        if (provider.detect(hw)) {
            return &provider;
        }
    }
    return nullptr;
}

/// The name Klipper's heater commands and bound_heater use: the last word of the
/// section name.
std::string_view short_name(std::string_view object) {
    const auto space = object.rfind(' ');
    return space == std::string_view::npos ? object : object.substr(space + 1);
}

} // namespace

Layout resolve(const PrinterDiscovery& hw) {
    const Provider* provider = match(hw);
    if (!provider) {
        return {};
    }
    Layout layout;
    layout.shared_extruder = provider->shared_extruder;
    for (const std::string& name : hw.tool_names()) {
        const auto number = name.size() > 1 && name.front() == 'T'
                                ? helix::text_io::parse_leading<int>(name.substr(1))
                                : std::nullopt;
        ToolHeater tool = number ? provider->tool(*number) : ToolHeater{};
        if (tool.heater.empty() || !has_object(hw, tool.heater)) {
            // A tool this table cannot place would heat some other tool's nozzle.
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
        if (short_name(tool.heater) == short_name(*bound)) {
            return tool.heater;
        }
    }
    return std::string();
}

} // namespace helix::tool_heaters
