// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ams_types.h"

#include <optional>
#include <string>
#include <string_view>

/// Where the filament stopped, read from AFC's fault sentence. Not from the position diagram under
/// it, which is a fixed text per error site and says less. The messages:
/// docs/devel/FILAMENT_BACKEND_AFC.md § "Channel 3".

namespace helix::afc {

/// The lane sensor an AFC fault message places the fault at: `CHECK FILAMENT AT TRIGGER` and
/// `LOAD TRIGGER NOT TRIGGERED` both fire with the prep switch made and the load switch never
/// reached, so both are the load sensor; `Runout triggered for lane <name> ...` is the prep
/// sensor opening mid-print; NONE for any other message.
[[nodiscard]] LaneSensor afc_fault_lane_sensor(std::string_view message);

/// Where the filament had got to when AFC raised @p message; nullopt for a message we do not know.
/// Case is ignored, and each fragment must sit on word boundaries, so a lane or file name cannot
/// match.
[[nodiscard]] std::optional<PathSegment> afc_fault_position(std::string_view message);

/// @p message without the diagram's two rows, every other line as it was. A message
/// afc_fault_position() does not know comes back unchanged.
[[nodiscard]] std::string afc_strip_position_diagram(std::string_view message);

} // namespace helix::afc
