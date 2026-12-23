// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_own_tool_numbers.h
 * @brief Capability of a tool changer whose tools each own a G-code number
 *
 * Reached with AmsBackend::as<IOwnToolNumbers>(). The tool changer implements
 * it. Without it a tool lane is named by its position.
 */

#pragma once

#include "ams_capability.h"

namespace helix {

class IOwnToolNumbers {
  public:
    /**
     * @brief The G-code number lane @p slot_index's tool owns, or -1
     *
     * The number its [tool] section configures, which an ASSIGN_TOOL remap
     * never moves and which may skip (T0, T2, T3).
     */
    [[nodiscard]] virtual int lane_own_tool_number(int slot_index) const = 0;

    /**
     * @brief The number `T<n>` and `T=<n>` reach lane @p slot_index's tool by now, or -1
     *
     * What ASSIGN_TOOL gave it, else the number it owns while no other tool holds that.
     */
    [[nodiscard]] virtual int lane_gcode_tool_number(int slot_index) const = 0;

  protected:
    ~IOwnToolNumbers() = default;
};

} // namespace helix
