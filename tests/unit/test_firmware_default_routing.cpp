// SPDX-License-Identifier: GPL-3.0-or-later
//
// The firmware DEFAULT tool->head map, declared per backend.

#include "firmware_routing.h"

#include "../catch_amalgamated.hpp"

using helix::FirmwareRouting;

TEST_CASE("FirmwareRouting: a tool's head under each backend's default map",
          "[filament][routing][firmware_routing]") {
    FirmwareRouting table;
    table.head_for_tool = {2, 0, 3, -1};
    table.fallback_head = -1;
    const struct {
        const char* name;
        FirmwareRouting routing;
        int tool;
        int head;
    } rows[] = {
        // Lane per tool: no upper bound, an AMS can grow lanes.
        {"identity", FirmwareRouting::identity(), 7, 7},
        {"identity", FirmwareRouting::identity(), 31, 31},
        {"identity, negative tool", FirmwareRouting::identity(), -1, -1},
        {"four heads", FirmwareRouting::fixed_heads(4, 0), 3, 3},
        {"four heads, past the last", FirmwareRouting::fixed_heads(4, 0), 4, 0},
        {"table", table, 0, 2},
        {"table, declared unmapped", table, 3, -1},
        {"table, past its end", table, 9, -1},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name, row.tool);
        CHECK(row.routing.head(row.tool) == row.head);
    }
}
