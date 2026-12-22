// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// FlashForge's Moonraker fork returns get_directory names as paths from the gcodes
// root where stock Moonraker returns the leaf. Navigation appends the name to the
// current path, so an uncut one doubles a segment and the Print Files panel wedges.

#include "moonraker_file_api.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("[moonraker_path_leaf] a directory entry name is cut to its last component",
          "[files][path][regression]") {
    const struct {
        const char* input;
        const char* leaf;
    } rows[] = {
        {"Gridfinity", "Gridfinity"},
        {"benchy.gcode", "benchy.gcode"},
        {"Feinkost/Gridfinity", "Gridfinity"}, // the value from the field report
        {"a/b/c", "c"},
        {"Feinkost/Gridfinity/", "Gridfinity"},
        {"", ""},
    };
    for (const auto& r : rows) {
        CAPTURE(r.input);
        CHECK(moonraker_path_leaf(r.input) == r.leaf);
    }
}
