// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_dryer_presentation.h
 * @brief The words a dryer page shows for a cycle, as pure functions of DryerInfo.
 */

#pragma once

#include "ams_drying_types.h"
#include "dryer_text.h"

#include <optional>
#include <string>

namespace helix::ui {

/// The status line under a running cycle's readout: what the dryer is doing and the
/// time left, "Heating · 3:25 left" or "Drying · 3:25 left". A backend that does not
/// report a phase, or a target to heat to, reads as drying; one that does not report the
/// time left shows none. Empty when no cycle is running.
[[nodiscard]] std::string drying_status_text(const DryerInfo& dryer);

using helix::format_duration_hours;
using helix::parse_duration_hours;

} // namespace helix::ui
