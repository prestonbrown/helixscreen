// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The bed temperature an in-app mesh calibration probes at. Inputs are decidegrees, the
// unit PrinterState's bed subjects hold.

#include "bed_mesh_probe_temp.h"

#include "../catch_amalgamated.hpp"

using helix::bed_mesh::kDefaultProbeBedTempC;
using helix::bed_mesh::probe_bed_temp_c;

TEST_CASE("probe bed temp: the target, a hotter bed, or 60", "[bed_mesh][probe_temp]") {
    CHECK(kDefaultProbeBedTempC == 60);
    struct Row {
        int target_deci, current_deci, probe_c;
    };
    const Row rows[] = {
        {1050, 240, 105}, // a set target wins
        {450, 200, 45},   // even below the default
        {1059, 240, 105}, // whole degrees, never above what was asked
        // The heat-and-wait also waits for cooling, so a hotter bed is probed as it is.
        {600, 1000, 100},
        {700, 950, 95},
        {450, 605, 60},
        {1050, 950, 105},
        // Heater off, bed warm from a print: floored so the wait is satisfied at once.
        {0, 952, 95},
        {0, 619, 61},
        // "Above 60" is strict.
        {0, 240, 60},
        {0, 609, 60},
        {0, 0, 60},
        // Neither a negative nor a fraction of a degree is a set target, and a
        // disconnected thermistor can read far below zero.
        {-10, 240, 60},
        {5, 240, 60},
        {0, -2730, 60},
    };
    for (const Row& row : rows) {
        CAPTURE(row.target_deci, row.current_deci);
        CHECK(probe_bed_temp_c(row.target_deci, row.current_deci) == row.probe_c);
    }
}
