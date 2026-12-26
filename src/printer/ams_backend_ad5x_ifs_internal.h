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

/// The ffmColor / ffmType pair to persist into Adventurer5M.json for one slot.
struct FfmSlotFields {
    std::string color; ///< ffmColorN value ("" or "#RRGGBB")
    std::string type;  ///< ffmTypeN value ("?" or a material name)
};

/// Map an in-memory slot (hex colour, material) onto the ffmColor/ffmType pair
/// stock ZMOD expects in Adventurer5M.json.
///
/// An unset entry keeps the firmware-native sentinels: live stock ZMOD FFMInfo
/// uses ffmColor='' and ffmType='?' for "no filament". Our in-memory "no colour"
/// placeholder is 808080 (parse_adventurer_json maps an empty ffmColor to it),
/// so both an empty hex and the placeholder mean "no colour".
///
/// A slot that HAS a material never gets an empty ffmColor, because zmod's
/// cmd_RUN_ZCOLOR (zmod_color.py) builds its "Change type" prompt button as
/// `CHANGE_ZCOLOR SLOT=n HEX={ffmColor}` with no TYPE= param. An empty ffmColor
/// makes that literal gcode `CHANGE_ZCOLOR SLOT=n HEX=`, and cmd_CHANGE_ZCOLOR
/// emits `action:prompt_end` BEFORE it validates, then raises because HEX and
/// TYPE are both empty - so the dialog closes and nothing reopens. Writing
/// zmod's own default colour instead of "" sidesteps it. Drop this branch if
/// zmod ever validates before closing the prompt.
[[nodiscard]] FfmSlotFields ffm_fields_for_slot(const std::string& hex,
                                                const std::string& material);

} // namespace helix::ams_backend_ad5x_ifs_detail

#endif // HELIX_HAS_IFS
