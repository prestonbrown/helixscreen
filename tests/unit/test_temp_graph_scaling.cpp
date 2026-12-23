// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/ui_temp_graph_scaling.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("Y-axis max grows past 80%, shrinks below 60%, and holds in between", "[scaling]") {
    constexpr TempGraphScaleParams defaults{};
    constexpr TempGraphScaleParams custom{.step = 50.0f,
                                          .floor = 100.0f,
                                          .ceiling = 400.0f,
                                          .expand_threshold = 0.90f,
                                          .shrink_threshold = 0.50f};
    struct Row {
        const char* name;
        float max;
        float temp;
        float buffer_max;
        float expected;
        TempGraphScaleParams params;
    };
    const Row rows[] = {
        {"at the expand threshold", 150.0f, 120.0f, 120.0f, 150.0f, defaults},
        {"just above it", 150.0f, 120.1f, 120.1f, 200.0f, defaults},
        {"the next step up", 250.0f, 205.0f, 205.0f, 300.0f, defaults},
        {"held at the ceiling", 300.0f, 500.0f, 500.0f, 300.0f, defaults},
        {"just above the shrink threshold", 200.0f, 121.0f, 121.0f, 200.0f, defaults},
        {"just below it", 200.0f, 119.9f, 119.9f, 150.0f, defaults},
        {"all the way down to the floor", 300.0f, 50.0f, 50.0f, 150.0f, defaults},
        {"below zero stays on the floor", 150.0f, -10.0f, -10.0f, 150.0f, defaults},
        {"a spike still on screen limits the shrink", 300.0f, 25.0f, 200.0f, 250.0f, defaults},
        {"a spike near the ceiling keeps it", 300.0f, 25.0f, 280.0f, 300.0f, defaults},
        {"custom: below 90%", 200.0f, 175.0f, 175.0f, 200.0f, custom},
        {"custom: above 90%", 200.0f, 185.0f, 185.0f, 250.0f, custom},
        {"custom: above 50%", 200.0f, 105.0f, 105.0f, 200.0f, custom},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(calculate_temp_graph_y_max(row.max, row.temp, row.buffer_max, row.params) ==
              row.expected);
    }
}
