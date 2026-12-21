// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_color_utils.cpp
 * @brief Unit tests for color_utils parsing and naming functions
 */

#include "../test_helpers/sample_checks.h"
#include "color_utils.h"

#include <map>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

// parse_hex_color Tests

TEST_CASE("parse_hex_color: valid 6-digit formats", "[color][parse]") {
    uint32_t rgb;

    SECTION("#RRGGBB format") {
        REQUIRE(helix::parse_hex_color("#FF0000", rgb) == true);
        REQUIRE(rgb == 0xFF0000);

        REQUIRE(helix::parse_hex_color("#00FF00", rgb) == true);
        REQUIRE(rgb == 0x00FF00);

        REQUIRE(helix::parse_hex_color("#0000FF", rgb) == true);
        REQUIRE(rgb == 0x0000FF);
    }

    SECTION("RRGGBB format (no hash)") {
        REQUIRE(helix::parse_hex_color("FF4444", rgb) == true);
        REQUIRE(rgb == 0xFF4444);
    }

    SECTION("0xRRGGBB format (C-style)") {
        REQUIRE(helix::parse_hex_color("0xFF4444", rgb) == true);
        REQUIRE(rgb == 0xFF4444);

        REQUIRE(helix::parse_hex_color("0XFF4444", rgb) == true);
        REQUIRE(rgb == 0xFF4444);
    }

    SECTION("Case insensitive") {
        REQUIRE(helix::parse_hex_color("#ff4444", rgb) == true);
        REQUIRE(rgb == 0xFF4444);

        REQUIRE(helix::parse_hex_color("#fF44Aa", rgb) == true);
        REQUIRE(rgb == 0xFF44AA);
    }
}

TEST_CASE("parse_hex_color: valid 3-digit shorthand", "[color][parse]") {
    uint32_t rgb;

    SECTION("#RGB expands to #RRGGBB") {
        REQUIRE(helix::parse_hex_color("#F00", rgb) == true);
        REQUIRE(rgb == 0xFF0000);

        REQUIRE(helix::parse_hex_color("#0F0", rgb) == true);
        REQUIRE(rgb == 0x00FF00);

        REQUIRE(helix::parse_hex_color("#00F", rgb) == true);
        REQUIRE(rgb == 0x0000FF);

        REQUIRE(helix::parse_hex_color("#ABC", rgb) == true);
        REQUIRE(rgb == 0xAABBCC);
    }

    SECTION("RGB without hash") {
        REQUIRE(helix::parse_hex_color("F44", rgb) == true);
        REQUIRE(rgb == 0xFF4444);
    }
}

TEST_CASE("parse_hex_color: whitespace handling", "[color][parse]") {
    uint32_t rgb;

    SECTION("Leading whitespace trimmed") {
        REQUIRE(helix::parse_hex_color("  #FF0000", rgb) == true);
        REQUIRE(rgb == 0xFF0000);

        REQUIRE(helix::parse_hex_color("\t#FF0000", rgb) == true);
        REQUIRE(rgb == 0xFF0000);
    }

    SECTION("Trailing whitespace trimmed") {
        REQUIRE(helix::parse_hex_color("#FF0000  ", rgb) == true);
        REQUIRE(rgb == 0xFF0000);

        REQUIRE(helix::parse_hex_color("#FF0000\n", rgb) == true);
        REQUIRE(rgb == 0xFF0000);
    }

    SECTION("Both leading and trailing") {
        REQUIRE(helix::parse_hex_color("  #FF0000  ", rgb) == true);
        REQUIRE(rgb == 0xFF0000);
    }
}

TEST_CASE("parse_hex_color: 0x prefix with shorthand", "[color][parse]") {
    uint32_t rgb;

    SECTION("0xRGB expands to 0xRRGGBB") {
        REQUIRE(helix::parse_hex_color("0xF00", rgb) == true);
        REQUIRE(rgb == 0xFF0000);

        REQUIRE(helix::parse_hex_color("0xABC", rgb) == true);
        REQUIRE(rgb == 0xAABBCC);
    }
}

TEST_CASE("parse_hex_color: invalid inputs", "[color][parse]") {
    uint32_t rgb = 0xDEADBEEF; // Sentinel value

    SECTION("Empty string") {
        REQUIRE(helix::parse_hex_color("", rgb) == false);
        REQUIRE(rgb == 0xDEADBEEF); // Unchanged
    }

    SECTION("Null pointer") {
        REQUIRE(helix::parse_hex_color(nullptr, rgb) == false);
    }

    SECTION("Whitespace only") {
        REQUIRE(helix::parse_hex_color("   ", rgb) == false);
        REQUIRE(helix::parse_hex_color("\t\n", rgb) == false);
    }

    SECTION("Invalid characters") {
        REQUIRE(helix::parse_hex_color("#GGGGGG", rgb) == false);
        REQUIRE(helix::parse_hex_color("#ZZZZZZ", rgb) == false);
        REQUIRE(helix::parse_hex_color("invalid", rgb) == false);
    }

    SECTION("Wrong digit count") {
        REQUIRE(helix::parse_hex_color("#FF", rgb) == false);      // 2 digits
        REQUIRE(helix::parse_hex_color("#FFFF", rgb) == false);    // 4 digits
        REQUIRE(helix::parse_hex_color("#FFFFF", rgb) == false);   // 5 digits
        REQUIRE(helix::parse_hex_color("#FFFFFFF", rgb) == false); // 7 digits
    }

    SECTION("Garbage after valid hex") {
        REQUIRE(helix::parse_hex_color("#FF0000garbage", rgb) == false);
        REQUIRE(helix::parse_hex_color("#FF0000 garbage", rgb) == false);
    }

    SECTION("Only prefix") {
        REQUIRE(helix::parse_hex_color("#", rgb) == false);
        REQUIRE(helix::parse_hex_color("0x", rgb) == false);
    }

    SECTION("Hash with only whitespace") {
        REQUIRE(helix::parse_hex_color("#   ", rgb) == false);
    }
}

// 8-digit #RRGGBBAA (prestonbrown/helixscreen#1419)

TEST_CASE("parse_hex_color: 8-digit #RRGGBBAA drops alpha", "[color][parse]") {
    uint32_t rgb = 0;

    SECTION("Alpha is shifted off, not masked off") {
        // The whole bug in one assertion. Consumers spelled the conversion
        // lv_color_hex(strtol(hex + 1, nullptr, 16)), handing lv_color_hex the
        // full 0x800080FF so it read red from bits 16-23 - RGB(00,80,FF),
        // bright azure, for a purple filament. Masking the alpha off with
        // & 0xFFFFFF instead of shifting reproduces that exact wrong answer,
        // so pin the value rather than just asserting "parsed".
        REQUIRE(helix::parse_hex_color("#800080FF", rgb));
        REQUIRE(rgb == 0x800080);
        REQUIRE(rgb != 0x0080FF);
    }

    SECTION("The alpha value does not change the result") {
        uint32_t opaque = 0;
        uint32_t clear = 0;
        REQUIRE(helix::parse_hex_color("#ED1C24FF", opaque));
        REQUIRE(helix::parse_hex_color("#ED1C2400", clear));
        REQUIRE(opaque == 0xED1C24);
        REQUIRE(clear == 0xED1C24);
    }

    SECTION("A high red byte does not saturate") {
        // strtol returns a signed long. On 32-bit ARM every 8-digit token with
        // RR >= 0x80 exceeds LONG_MAX and clamps to 0x7FFFFFFF, which renders
        // white - a failure no x86 dev host or x86 CI run can reproduce.
        // parse_hex_color accumulates into a uint32_t, so this holds anywhere.
        REQUIRE(helix::parse_hex_color("#FF0000FF", rgb));
        REQUIRE(rgb == 0xFF0000);
        REQUIRE(helix::parse_hex_color("#80000000", rgb));
        REQUIRE(rgb == 0x800000);
    }

    SECTION("Accepted bare and with the 0x prefix") {
        REQUIRE(helix::parse_hex_color("800080FF", rgb));
        REQUIRE(rgb == 0x800080);
        REQUIRE(helix::parse_hex_color("0x800080FF", rgb));
        REQUIRE(rgb == 0x800080);
    }

    SECTION("The digit-count boundary still holds at 7 and 9") {
        uint32_t sentinel = 0xDEADBEEF;
        REQUIRE(helix::parse_hex_color("#FFFFFFF", sentinel) == false);
        REQUIRE(helix::parse_hex_color("#800080FFA", sentinel) == false);
        REQUIRE(sentinel == 0xDEADBEEF);
    }
}

TEST_CASE("parse_hex_color: 8-digit through the optional overload", "[color][parse]") {
    const auto purple = helix::parse_hex_color(std::string("#800080FF"));
    REQUIRE(purple.has_value());
    REQUIRE(*purple == 0x800080);
}

// parse_hex_color optional overload Tests

TEST_CASE("parse_hex_color optional overload", "[color]") {
    SECTION("parses standard 6-digit hex with #") {
        auto result = helix::parse_hex_color(std::string("#FF0000"));
        REQUIRE(result.has_value());
        REQUIRE(*result == 0xFF0000);
    }
    SECTION("parses without # prefix") {
        auto result = helix::parse_hex_color(std::string("00FF00"));
        REQUIRE(result.has_value());
        REQUIRE(*result == 0x00FF00);
    }
    SECTION("parses 3-digit shorthand") {
        auto result = helix::parse_hex_color(std::string("#F00"));
        REQUIRE(result.has_value());
        REQUIRE(*result == 0xFF0000);
    }
    SECTION("returns nullopt for empty string") {
        auto result = helix::parse_hex_color(std::string(""));
        REQUIRE_FALSE(result.has_value());
    }
    SECTION("returns nullopt for invalid hex") {
        auto result = helix::parse_hex_color(std::string("#ZZZZZZ"));
        REQUIRE_FALSE(result.has_value());
    }
    SECTION("handles whitespace") {
        auto result = helix::parse_hex_color(std::string("  #0000FF  "));
        REQUIRE(result.has_value());
        REQUIRE(*result == 0x0000FF);
    }
}

// describe_color Tests

TEST_CASE("describe_color: basic colors", "[color][describe]") {
    SECTION("Pure red") {
        std::string name = helix::describe_color(0xFF0000);
        REQUIRE(name.find("Red") != std::string::npos);
    }

    SECTION("Pure green") {
        std::string name = helix::describe_color(0x00FF00);
        REQUIRE(name.find("Green") != std::string::npos);
    }

    SECTION("Pure blue") {
        std::string name = helix::describe_color(0x0000FF);
        REQUIRE(name.find("Blue") != std::string::npos);
    }
}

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

TEST_CASE("describe_color: grayscale", "[color][describe]") {
    REQUIRE(helix::describe_color(0xFFFFFF) == "White");
    REQUIRE(helix::describe_color(0x000000) == "Deep Black");
    REQUIRE(helix::describe_color(0x0A0A0A) == "Deep Black");

    std::string gray = helix::describe_color(0x808080);
    REQUIRE(gray.find("Gray") != std::string::npos);
}

TEST_CASE("describe_color: near-blacks read as Black", "[color][describe]") {
    for (uint32_t rgb : {0x1A1A1A, 0x111111, 0x0B0D14, 0x1E1E2E, 0x02061A}) {
        INFO(std::hex << rgb);
        REQUIRE(helix::describe_color(rgb) == "Black");
    }
    REQUIRE(helix::describe_color(0x4A4A4A) == "Deep Gray");
    REQUIRE(helix::describe_color(0x282828) == "Black");
    // Saturated dark colors keep their hue.
    REQUIRE(helix::describe_color(0x1A237E).find("Blue") != std::string::npos);
}

TEST_CASE("describe_color: near-whites read as White", "[color][describe]") {
    REQUIRE(helix::describe_color(0xF5F5F5) == "White");
    REQUIRE(helix::describe_color(0xFFFFFF) == "White");
    REQUIRE(helix::describe_color(0xE8E8E8) == "Pale Gray");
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

TEST_CASE("nearest_palette_key picks the closest entry by RGB distance", "[color_utils][palette]") {
    const std::vector<std::pair<int, uint32_t>> palette = {
        {0, 0xFFFFFF}, {1, 0xF72224}, {2, 0x161616}, {3, 0x0ACC38}};
    CHECK(helix::nearest_palette_key(palette, 0xFFFFFF, -1) == 0);
    CHECK(helix::nearest_palette_key(palette, 0xE01010, -1) == 1);
    CHECK(helix::nearest_palette_key(palette, 0x000000, -1) == 2);
    CHECK(helix::nearest_palette_key(palette, 0x10D040, -1) == 3);
}

TEST_CASE("nearest_palette_key returns the fallback for an empty palette",
          "[color_utils][palette]") {
    const std::vector<std::pair<int, uint32_t>> none;
    CHECK(helix::nearest_palette_key(none, 0x123456, -7) == -7);
}

TEST_CASE("nearest_palette_key keeps the first of two equally close entries",
          "[color_utils][palette]") {
    const std::map<int, uint32_t> palette = {{5, 0x000010}, {9, 0x000030}};
    CHECK(helix::nearest_palette_key(palette, 0x000020, 0) == 5);
}
