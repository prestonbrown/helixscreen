// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ams_action_table.h
 * @brief A backend's device actions as a constant table
 *
 * A DeviceActionRow says how a control looks. A DeviceActionSpec adds the command it sends and
 * what it is repeated over. What only the running printer knows (the value now, why the
 * control is grey) comes from AmsEngineBackend::action_state_locked().
 */

#pragma once

#include "ams_device_action_rows.h"
#include "ams_types.h"

#include <any>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace helix::printer {

/// One thing a row is repeated over: a lane, a head, a unit.
struct ActionTarget {
    std::string key = {};   ///< appended to the row's id: "", "_T0", "_lane1"
    std::string name = {};  ///< what {t} becomes in the command
    std::string label = {}; ///< appended to the row's label
    int slot = -1;
    int tool = -1;
    std::string extruder = {};
};

struct DeviceActionSpec {
    DeviceActionRow row;
    /// {t} is the target's name and {v} the value. Null: run_action() carries it out.
    const char* gcode = nullptr;
    /// A toggle's off command, for firmware where the value alone cannot say it.
    const char* gcode_off = nullptr;
    /// Which target list the row uses, in the backend's own numbering. 0 is the whole system.
    uint8_t target = 0;
    /// One control for all targets, sent as one script with a line for each.
    bool all_targets = false;
};

struct DeviceActionTable {
    const DeviceActionSpec* rows = nullptr;
    std::size_t count = 0;

    DeviceActionTable() = default;
    template <std::size_t N>
    constexpr DeviceActionTable(const DeviceActionSpec (&table)[N]) : rows(table), count(N) {}
};

/// What a row shows now. The default shows it as declared.
struct ActionState {
    /// Empty: the firmware publishes no value. The engine then shows the last one Klipper
    /// took, else the row's own.
    std::any value;
    const char* disabled = nullptr; ///< the reason, as a catalog key
    const char* label = nullptr;
    const char* icon = nullptr;
    std::optional<float> min_value;
    std::optional<float> max_value;
    std::vector<std::string> options;
    const char* guided_flow = nullptr;
    bool offered = true;
};

} // namespace helix::printer
