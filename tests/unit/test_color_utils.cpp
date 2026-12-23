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

TEST_CASE("parse_hex_color reads 3, 6 and 8 digits and refuses anything else", "[color][parse]") {
    struct Row {
        const char* input;
        std::optional<uint32_t> rgb;
    };
    const Row rows[] = {
        {"#FF0000", 0xFF0000},
        {"#0000FF", 0x0000FF},
        {"FF4444", 0xFF4444},
        {"0xFF4444", 0xFF4444},
        {"0XFF4444", 0xFF4444},
        {"#fF44Aa", 0xFF44AA},
        {"#ABC", 0xAABBCC},
        {"F44", 0xFF4444},
        {"0xABC", 0xAABBCC},
        {" \t#FF0000", 0xFF0000},
        {"#FF0000  \n", 0xFF0000},
        // #RRGGBBAA (#1419): the alpha is shifted off, not masked off, and a
        // high red byte does not saturate where long is 32 bits.
        {"#800080FF", 0x800080},
        {"#ED1C2400", 0xED1C24},
        {"#80000000", 0x800000},
        {"800080FF", 0x800080},
        {"0x800080FF", 0x800080},
        {"", std::nullopt},
        {" \t\n", std::nullopt},
        {"#GGGGGG", std::nullopt},
        {"invalid", std::nullopt},
        {"#FF", std::nullopt},
        {"#FFFF", std::nullopt},
        {"#FFFFF", std::nullopt},
        {"#FFFFFFF", std::nullopt},
        {"#800080FFA", std::nullopt},
        {"#FF0000garbage", std::nullopt},
        {"#FF0000 garbage", std::nullopt},
        {"#", std::nullopt},
        {"0x", std::nullopt},
        {"#   ", std::nullopt},
    };
    for (const Row& row : rows) {
        INFO('"' << row.input << '"');
        uint32_t out = 0xDEADBEEF; // untouched on refusal
        CHECK(helix::parse_hex_color(row.input, out) == row.rgb.has_value());
        CHECK(out == row.rgb.value_or(0xDEADBEEF));
        CHECK(helix::parse_hex_color(std::string(row.input)) == row.rgb);
    }
    uint32_t out = 0;
    CHECK_FALSE(helix::parse_hex_color(nullptr, out));
}

// describe_color Tests

TEST_CASE("describe_color: hues between green and blue", "[color][describe]") {
    auto hue_word = [](uint32_t rgb) {
        const std::string name = helix::describe_color(rgb);
        return name.substr(name.rfind(' ') + 1);
    };
    CHECK(hue_word(0x1E88E5) == "Blue"); // clear blue, hue 208
    CHECK(hue_word(0x2196F3) == "Blue"); // hue 207
    CHECK(hue_word(0x1E90FF) == "Blue"); // hue 210
    // Teal and cyan share hues; a dark one, or a light one leaning green, is teal.
    CHECK(hue_word(0x00FFFF) == "Cyan"); // hue 180, lightness 50
    CHECK(hue_word(0x00CED1) == "Cyan"); // dark turquoise: hue 181, lightness 41
    CHECK(hue_word(0x00BCD4) == "Cyan"); // hue 187
    CHECK(hue_word(0x26C6DA) == "Cyan"); // hue 187, saturation 71
    CHECK(hue_word(0x008080) == "Teal"); // HTML teal: hue 180, lightness 25
    CHECK(hue_word(0x009688) == "Teal"); // hue 174
    CHECK(hue_word(0x20B2AA) == "Teal"); // light sea green: hue 177, lightness 41
    CHECK(hue_word(0x00C853) == "Green");
}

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

// nearest_palette_key Tests

TEST_CASE("nearest_palette_key picks the closest entry by RGB distance, the first on a tie",
          "[color_utils][palette]") {
    const std::vector<std::pair<int, uint32_t>> palette = {
        {0, 0xFFFFFF}, {1, 0xF72224}, {2, 0x161616}, {3, 0x0ACC38}};
    CHECK(helix::nearest_palette_key(palette, 0xFFFFFF, -1) == 0);
    CHECK(helix::nearest_palette_key(palette, 0xE01010, -1) == 1);
    CHECK(helix::nearest_palette_key(palette, 0x000000, -1) == 2);
    CHECK(helix::nearest_palette_key(palette, 0x10D040, -1) == 3);

    const std::map<int, uint32_t> tied = {{5, 0x000010}, {9, 0x000030}};
    CHECK(helix::nearest_palette_key(tied, 0x000020, 0) == 5);
}
