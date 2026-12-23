// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_mapping_build_tool_info.cpp
 * @brief helix::filament_mapping::build_tool_info: per-tool info from the slicer palette.
 *
 * Moonraker does not always report filament_colors (OrcaSlicer files on a K2 Plus carry only
 * filament_type). The gray a tool gets then is a stand-in, flagged color-unknown so neither the
 * chip nor the nearest-color search reads it as the slicer's choice.
 */

#include "filament_mapping_plan.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

TEST_CASE("build_tool_info: one entry per color or material, gray only as a stand-in",
          "[filament][mapping][tool_info]") {
    struct Tool {
        std::optional<uint32_t> color; ///< nullopt: color-unknown, painted gray
        const char* material;
    };
    struct Row {
        std::vector<std::string> colors;
        std::vector<std::string> materials;
        std::vector<Tool> tools;
    };
    const Row rows[] = {
        {{}, {}, {}},
        {{"#FF0000", "#00FF00", "#0000FF"},
         {"PLA", "PETG", "ABS"},
         {{0xFF0000, "PLA"}, {0x00FF00, "PETG"}, {0x0000FF, "ABS"}}},
        {{"#111111", "#222222"}, {"PLA"}, {{0x111111, "PLA"}, {0x222222, ""}}},
        {{"#111111"}, {"PLA", "PETG"}, {{0x111111, "PLA"}, {{}, "PETG"}}},
        {{}, {"PLA", "ASA"}, {{{}, "PLA"}, {{}, "ASA"}}},
        // `filament_colour = ;#00FF00;` leaves real gaps in a usable palette.
        {{"", "#00FF00", "not-a-color"},
         {"PLA", "PETG", "ABS"},
         {{{}, "PLA"}, {0x00FF00, "PETG"}, {{}, "ABS"}}},
    };
    for (const auto& row : rows) {
        INFO("colors " << row.colors.size() << ", materials " << row.materials.size());
        const auto tools = helix::filament_mapping::build_tool_info(row.colors, row.materials);
        REQUIRE(tools.size() == row.tools.size());
        for (size_t i = 0; i < tools.size(); ++i) {
            INFO("tool " << i);
            CHECK(tools[i].tool_index == static_cast<int>(i));
            CHECK(tools[i].color_known == row.tools[i].color.has_value());
            CHECK(tools[i].color_rgb == row.tools[i].color.value_or(0x808080));
            CHECK(tools[i].material == row.tools[i].material);
        }
    }
}
