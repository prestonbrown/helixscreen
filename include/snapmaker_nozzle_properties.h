// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/**
 * @file snapmaker_nozzle_properties.h
 * @brief The Snapmaker U1's per-head nozzle call, as pure functions
 *
 * The U1 keeps each head's fitted nozzle (diameter, flow type) outside
 * printer.cfg and lets the Klipper webhook `control/nozzle_properties`, which
 * Moonraker proxies as `printer.control.nozzle_properties`, change it. This
 * header names the choices a user can pick, builds the call's params from what
 * a head reports and what the user wants, and reads the firmware's reply. No
 * I/O: the backend sends the call (AmsBackendSnapmaker::send_nozzle_change()).
 *
 * The firmware refuses a call in a successful JSON-RPC reply whose result is
 * {"state": "error", "message": ...}; only {"state": "success"} means the nozzle
 * changed. It needs `diameter` in every call, even a flow-type-only change.
 */

#include "core/snapmaker_nozzle_firmware.h"
#include "json_fwd.h"

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::snapmaker::nozzle {

/// The JSON-RPC method that changes a head's nozzle.
inline constexpr const char* kMethod = "printer.control.nozzle_properties";
/// How long a change may go unanswered.
inline constexpr uint32_t kTimeoutMs = 10000;
// kDiameters, kStandard, kHighFlow and kHighFlowDiameter come from
// core/snapmaker_nozzle_firmware.h.

/// One head's nozzle. Unset: the head has not reported it, or the caller does
/// not want that field changed.
struct Nozzle {
    std::optional<double> diameter;
    std::optional<std::string> volume_type;
};

enum class ReplyKind { Accepted, Refused, Unexpected };

/// What the firmware answered. @c message is its words for a refusal.
struct Reply {
    ReplyKind kind = ReplyKind::Unexpected;
    std::string message;
};

/// The flow-type choices as shown: "Standard", "High Flow".
[[nodiscard]] std::vector<std::string> flow_options();

/// "Standard" for "standard", "High Flow" for "high_flow"; "" for anything else.
[[nodiscard]] std::string flow_option(const std::string& volume_type);
/// "standard" or "high_flow" for an option; nullopt for any other text.
[[nodiscard]] std::optional<std::string> volume_type_from_option(const std::string& option);

/// Whether the head's flow type can be changed: it reports a listed diameter, and
/// is at 0.4 mm or already on High Flow (a head can always leave High Flow).
[[nodiscard]] bool flow_selectable(const Nozzle& reported);

/// The params that change head @p head from @p reported to @p wanted, or nullopt
/// when nothing is to be sent: nothing differs, the diameter is unlisted or
/// unknown, or High Flow is asked for away from 0.4 mm. A move away from 0.4 mm
/// takes a High Flow head back to standard flow.
[[nodiscard]] std::optional<nlohmann::json> change_params(int head, const Nozzle& reported,
                                                          const Nozzle& wanted);

/// Reads the firmware's answer: the whole JSON-RPC message or just its result.
[[nodiscard]] Reply read_reply(const nlohmann::json& response);

} // namespace helix::snapmaker::nozzle
