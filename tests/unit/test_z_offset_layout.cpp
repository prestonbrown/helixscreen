// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_z_offset_layout.cpp
 * @brief The Z offset widget's value text. Its size rung is choose_size_rung's
 * (test_size_rung.cpp).
 */

#include "src/ui/panel_widgets/z_offset_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("z_offset value text: decimals, sign and the unknown value", "[z_offset][layout]") {
    struct Row {
        int microns;
        int decimals;
        const char* text;
    };
    const Row rows[] = {
        {0, 2, "0.00"},     {0, 3, "0.000"},      {50, 3, "0.050"}, {-125, 3, "-0.125"},
        {-126, 2, "-0.13"}, {-4, 2, "0.00"},      {4, 2, "0.00"},   {-6, 2, "-0.01"},
        {1250, 3, "1.250"}, {-2000, 3, "-2.000"},
    };
    for (const auto& r : rows) {
        INFO(r.microns << "um at " << r.decimals);
        CHECK(format_z_offset_value(r.microns, r.decimals) == r.text);
    }
    CHECK(format_z_offset_value(std::nullopt, 3) == "--");
}
