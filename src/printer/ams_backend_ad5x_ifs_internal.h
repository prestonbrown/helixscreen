// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#if HELIX_HAS_IFS

#include "json_fwd.h"

#include <optional>
#include <string>
#include <utility>
#include <vector>

/// Helpers that more than one of the AD5X IFS backend's source files needs.
namespace helix::ams_backend_ad5x_ifs_detail {

/// Z-Mod's change macro; its last_data.channel is the change in flight.
inline constexpr const char* kZmodChangeMacro = "gcode_macro END_CHANGE_FILAMENT";
/// last_data.channel when no change is running.
inline constexpr int kZmodChangeIdleChannel = 99;

/// The change macro's last_data.channel in this status frame; nullopt when the
/// frame does not carry it (a diff frame without last_data did not change it).
[[nodiscard]] std::optional<int> zmod_change_channel(const nlohmann::json& status);

/// Slot registry units for @p ports ports, four to a unit: one physical IFS
/// each. A single IFS keeps the plain "IFS" name; slot names are the 1-based
/// port numbers, which reorganize() keys on, so a lane keeps its state when
/// the count changes.
[[nodiscard]] std::vector<std::pair<std::string, std::vector<std::string>>> ifs_units(int ports);

} // namespace helix::ams_backend_ad5x_ifs_detail

#endif // HELIX_HAS_IFS
