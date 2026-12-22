// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

TEST_CASE("a screen height picks its breakpoint suffix", "[display_resolution][breakpoint]") {
    // Height alone decides: an ultra-wide 1920x440 lays out as small.
    struct Row {
        int height;
        const char* suffix;
    };
    const Row rows[] = {
        {0, "_micro"},    {240, "_micro"},  {272, "_micro"},    {273, "_tiny"},
        {320, "_tiny"},   {390, "_tiny"},   {391, "_small"},    {400, "_small"},
        {440, "_small"},  {460, "_small"},  {461, "_medium"},   {480, "_medium"},
        {550, "_medium"}, {551, "_large"},  {600, "_large"},    {700, "_large"},
        {701, "_xlarge"}, {720, "_xlarge"}, {1080, "_xxlarge"}, {7680, "_xxlarge"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.height);
        CHECK(std::string(theme_manager_get_breakpoint_suffix(row.height)) == row.suffix);
    }
}
