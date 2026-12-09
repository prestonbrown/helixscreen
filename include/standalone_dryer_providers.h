// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Standalone dryers HelixScreen reads natively from Klipper status. The ONLY place
// that names a dryer's Klipper object or commands: generic code (the subscription
// builder, the registry, helix.dryer.native) asks these functions. Adding a dryer
// is one row in standalone_dryer_providers.cpp.

#include "json_fwd.h"
#include "standalone_dryer.h"

#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix {
class PrinterDiscovery;
} // namespace helix

namespace helix::standalone_dryer {

/// {object: [fields]} for every row this printer matches; empty on the rest.
[[nodiscard]] nlohmann::json required_status_objects(const PrinterDiscovery& hw);

/// Whether any row reads @p klipper_object, whatever printer is connected.
[[nodiscard]] bool handles_object(std::string_view klipper_object);

/// First tokens of every command native dryer @p dryer_id sends, upper case, for
/// send-layer allowlists; empty for an id no row owns.
[[nodiscard]] std::vector<std::string> command_tokens(const std::string& dryer_id);

/// The dryers this printer's matched rows provide, ready to register.
[[nodiscard]] std::vector<DryerSpec> native_dryers(const PrinterDiscovery& hw);

/// The commands for native dryer @p dryer_id, sent through @p send.
[[nodiscard]] DryerControl native_control(const std::string& dryer_id,
                                          StandaloneDryerRegistry::GcodeSender send);

/// What @p status says about native dryer @p dryer_id, or nullopt when the frame does
/// not mention its object. Delta-safe: fields the frame leaves out stay disengaged.
[[nodiscard]] std::optional<DryerReading> read_status(const std::string& dryer_id,
                                                      const nlohmann::json& status);

} // namespace helix::standalone_dryer
