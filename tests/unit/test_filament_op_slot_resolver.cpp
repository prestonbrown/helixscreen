// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_op_slot_resolver.cpp
 * @brief Which slot a filament op acts on, and which op buttons a print or a busy unit greys.
 */

#include "filament_op_slot_resolver.h"

#include <optional>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsSystemInfo;

using helix::ui::kActiveHeadSlot;
using helix::ui::kExternalSpoolSlot;
using helix::ui::resolve_op_button_slot;

// A single extruder behind several lanes takes the loaded lane from current_slot, never from the
// tool number (#1065). The selected tool wins wherever a map or a toolchanger gives it a lane.
TEST_CASE("resolve_op_button_slot picks the lane the buttons act on",
          "[filament][op_slot][bypass][1324]") {
    struct Row {
        const char* name;
        std::vector<int> tool_map;
        int current_slot, selected_tool, tool_count;
        bool unaccounted;
        int slot;
    };
    const std::vector<int> ident = {0, 1, 2, 3};
    const Row rows[] = {
        {"one tool, no map", {}, 1, 0, 1, false, 1},
        {"one tool, map all unmapped", {-1, -1, -1, -1}, 2, 0, 1, false, 2},
        {"one tool, mapped -1 falls through", {-1}, 3, 0, 1, false, 3},
        {"nothing loaded", {}, -1, 0, 1, false, -1},
        // Filament at the toolhead that no lane claims (#1324).
        {"unaccounted, T0", ident, -1, 0, 4, true, kActiveHeadSlot},
        {"unaccounted, T3", ident, -1, 3, 4, true, kActiveHeadSlot},
        {"accounted, T3", ident, -1, 3, 4, false, 3},
        {"bypass outranks unaccounted", ident, kExternalSpoolSlot, 0, 4, true, kExternalSpoolSlot},
        // Bypass is not a lane, so no map entry can describe it.
        {"bypass, one tool", ident, kExternalSpoolSlot, 0, 1, false, kExternalSpoolSlot},
        {"bypass over a remap", {3, 2, 1, 0}, kExternalSpoolSlot, 0, 4, false, kExternalSpoolSlot},
        {"toolchanger, no map", {}, 0, 2, 4, false, 2},
        {"map, one tool", {3, 1, 0}, 1, 0, 1, false, 3},
        {"map, four tools", {3, 1, 0}, 1, 2, 4, false, 0},
        {"selected over the loaded lane", ident, 3, 0, 4, false, 0},
        {"remapped selection", {3, 2, 1, 0}, 1, 0, 4, false, 3},
        // Snapmaker U1: the selected head, even mid-change.
        {"U1, selection differs", ident, 3, 1, 4, false, 1},
        {"U1, stuck current_slot", ident, -1, 3, 4, false, 3},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        AmsSystemInfo sys;
        sys.tool_to_slot_map = r.tool_map;
        sys.current_slot = r.current_slot;
        CHECK(resolve_op_button_slot(sys, r.selected_tool, r.tool_count, r.unaccounted) == r.slot);
    }
}
