// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_nozzle_temps_widget.cpp
 * @brief NozzleTempsWidget builds one row per distinct physical extruder.
 */

#include "src/ui/panel_widgets/nozzle_temps_widget.h"
#include "tool_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

// Filament lanes (AFC, Happy Hare, ERCF) are N logical tools on one physical extruder.
TEST_CASE("NozzleTempsWidget: one nozzle row per distinct physical extruder",
          "[nozzle_temps][panel_widget][afc]") {
    struct Row {
        const char* name;
        std::vector<std::optional<std::string>> tools; // each tool's extruder
        std::vector<std::string> expected;
    };
    const Row rows[] = {
        {"four lanes, one extruder",
         {"extruder", "extruder", "extruder", "extruder"},
         {"extruder"}},
        {"a toolchanger keeps its order",
         {"extruder", "extruder1", "extruder2", "extruder3"},
         {"extruder", "extruder1", "extruder2", "extruder3"}},
        {"an unmapped tool", {"extruder", std::nullopt}, {"extruder"}},
        {"an empty extruder name", {"extruder", "", "extruder1"}, {"extruder", "extruder1"}},
        {"no tools", {}, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::vector<ToolInfo> tools;
        for (const auto& extruder : row.tools) {
            ToolInfo t;
            t.index = static_cast<int>(tools.size());
            t.name = "T" + std::to_string(t.index);
            t.extruder_name = extruder;
            tools.push_back(std::move(t));
        }
        CHECK(distinct_extruder_names(tools) == row.expected);
    }
}
