// SPDX-License-Identifier: GPL-3.0-or-later
#include "standalone_dryer_providers.h"

#include "hv/json.hpp"

namespace helix::standalone_dryer {

nlohmann::json required_status_objects(const PrinterDiscovery&) {
    return nlohmann::json::object();
}

bool handles_object(std::string_view) {
    return false;
}

std::vector<DryerSpec> native_dryers(const PrinterDiscovery&) {
    return {};
}

DryerControl native_control(const std::string&, StandaloneDryerRegistry::GcodeSender) {
    return {};
}

std::optional<DryerReading> read_status(const std::string&, const nlohmann::json&) {
    return std::nullopt;
}

} // namespace helix::standalone_dryer
