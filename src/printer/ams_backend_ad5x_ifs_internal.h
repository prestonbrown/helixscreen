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

/// The ffmColorN / ffmTypeN fields of Adventurer5M.json for one lane, as JSON. @p hex is bare,
/// empty for no color.
///
/// No filament reads as color '' and type '?'. A lane with a type and no color gets zmod's own
/// default color: with an empty one its "Change type" button sends `CHANGE_ZCOLOR HEX=`, which
/// closes the dialog and then raises.
[[nodiscard]] std::string ffm_fields_for_slot(int slot_index, const std::string& hex,
                                              const std::string& material);
/// Bare hex color and type of those fields, each empty where the lane has none.
[[nodiscard]] std::pair<std::string, std::string> ffm_field_values(int slot_index,
                                                                   const std::string& fields);

} // namespace helix::ams_backend_ad5x_ifs_detail

#endif // HELIX_HAS_IFS
