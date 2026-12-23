// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"

#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("nav_width_suffix picks the rung for a screen", "[theme][nav-width]") {
    struct Row {
        int32_t w;
        int32_t h;
        const char* suffix;
    };
    const Row rows[] = {
        // Micro is decided on height alone.
        {480, 272, "_micro"},
        {480, 320, "_tiny"},
        {272, 480, "_tiny"},
        // The width ladder.
        {480, 800, "_tiny"},
        {800, 480, "_small"},
        {1024, 600, "_medium"},
        {1280, 800, "_large"},
        // Ultrawide is capped though its width says "_large"; the shortest go a rung lower.
        {1920, 480, "_small"},
        {2560, 600, "_small"},
        {1920, 390, "_tiny"},
        {1280, 320, "_tiny"},
        // The ultrawide edge: 2.5:1 exactly is not ultrawide.
        {1200, 480, "_large"},
        {1201, 480, "_small"},
        // A very tall portrait screen.
        {320, 1480, "_tiny"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.w, row.h);
        CHECK(std::string(nav_width_suffix(row.w, row.h)) == row.suffix);
    }
}
