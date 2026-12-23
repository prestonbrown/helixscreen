// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_color_utils.cpp
 * @brief Unit tests for color_utils parsing and naming functions
 */

#include "../test_helpers/sample_checks.h"
#include "color_utils.h"

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

// describe_color Tests

TEST_CASE("describe_color names the neutral range", "[color][describe]") {
    const std::pair<uint32_t, const char*> rows[] = {
        {0x000000, "Deep Black"}, {0x0A0A0A, "Deep Black"}, {0x02061A, "Black"},
        {0x0B0D14, "Black"},      {0x111111, "Black"},      {0x1A1A1A, "Black"},
        {0x1E1E2E, "Black"},      {0x282828, "Black"},      {0x4A4A4A, "Deep Gray"},
        {0xE8E8E8, "Pale Gray"},  {0xF5F5F5, "White"},      {0xFFFFFF, "White"},
    };
    for (const auto& [rgb, name] : rows) {
        INFO(std::hex << rgb);
        CHECK(helix::describe_color(rgb) == name);
    }
    CHECK(helix::describe_color(0x808080).find("Gray") != std::string::npos);
    // A saturated dark color keeps its hue.
    CHECK(helix::describe_color(0x1A237E).find("Blue") != std::string::npos);
}

TEST_CASE("is_derived_color_name: describe_color's own names", "[color][describe]") {
    for (const char* name :
         {"Black", "Deep Black", "White", "Gray", "Dark Gray", "Pale Gray", "Red", "Vibrant Red",
          "Deep Muted Teal", "Light Soft Blue", "Medium Grayish Lime", "Pale Pink"}) {
        INFO(name);
        CHECK(helix::is_derived_color_name(name));
    }
    for (const char* name :
         {"Galaxy Black", "Navy", "Warm Grey", "", "Red Dark", "Gray Gray", "Dark", "Vibrant",
          "Dark  Gray", " Black", "black", "Vibrant Gray", "Dark Black"}) {
        INFO('"' << name << '"');
        CHECK_FALSE(helix::is_derived_color_name(name));
    }
}

TEST_CASE("is_derived_color_name accepts every name describe_color gives", "[color][describe]") {
    helix::test::SampleChecks samples;
    for (uint32_t r = 0; r <= 0xFF; r += 0x11)
        for (uint32_t g = 0; g <= 0xFF; g += 0x11)
            for (uint32_t b = 0; b <= 0xFF; b += 0x11) {
                const std::string name = helix::describe_color((r << 16) | (g << 8) | b);
                INFO(name);
                SAMPLE_REQUIRE(samples, helix::is_derived_color_name(name), name);
            }
    samples.done(16 * 16 * 16);
}
