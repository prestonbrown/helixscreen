// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/api/moonraker_api_internal.h"

#include <vector>

#include "../catch_amalgamated.hpp"

using moonraker_internal::parse_filament_weights;
using nlohmann::json;

// An empty result means "unknown", so the caller checks every tool. A 0.0 standing in for an
// entry that did not parse would read as "tool unused" and skip that tool's material checks.
TEST_CASE("parse_filament_weights reads every form the metadata takes",
          "[moonraker][metadata][weights][json_coercion][2208]") {
    const struct {
        const char* metadata;
        std::vector<double> want;
    } rows[] = {
        {R"({"filament_weights": [0.0, 0.0, 0.0, 12.5]})", {0, 0, 0, 12.5}},
        // Some Moonraker builds expose used-mm per tool here; only >0 or ==0 matters.
        {R"({"filament_used": [0.0, 0.0, 4123.5, 0.0]})", {0, 0, 4123.5, 0}},
        {R"({"filament_used": "0.0;0.0;0.0;12.5"})", {0, 0, 0, 12.5}},
        {R"({"filament_used": "0.0,0.0,0.0,12.5"})", {0, 0, 0, 12.5}},
        {R"({})", {}},
        {R"({"filament_weights": null})", {}},
        {R"({"filament_weights": [1.0, 2.0], "filament_used": [99.0, 99.0]})", {1, 2}},
        {R"({"filament_weights": ["12.5", "0", 3.25]})", {12.5, 0, 3.25}},
        {R"({"filament_used": ["0", "4123.5"]})", {0, 4123.5}},
        {R"({"filament_weights": [1.5, "garbage", 4.0]})", {}},
        {R"({"filament_weights": [1.5, null, 4.0]})", {}},
        {R"({"filament_used": ["12.5", "abc"]})", {}},
        {R"({"filament_used": ["12.5", "inf"]})", {}},
        {R"({"filament_used": "1.5,xyz,4.0"})", {}},
        {R"({"filament_used": "1.5,,4.0"})", {}},
        // Cura's filament_weights are the spool weight of every extruder in the profile, used
        // or not. Every other slicer's are the grams each extruder used.
        {R"({"slicer": "Cura", "filament_weights": [1000.0, 0.0, 1000.0]})", {}},
        {R"({"slicer": "OrcaSlicer", "filament_weights": [1000.0, 0.0, 1000.0]})", {1000, 0, 1000}},
    };
    for (const auto& row : rows) {
        INFO(row.metadata);
        CHECK(parse_filament_weights(json::parse(row.metadata)) == row.want);
    }
}
