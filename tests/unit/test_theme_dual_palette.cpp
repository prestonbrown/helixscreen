// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_loader.h"

#include <array>
#include <cstdio>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("ThemeData mode support - one palette filled", "[theme][dual-palette]") {
    // In ModePalette::color_names() order, screen_bg through focus.
    const std::array<const char*, 16> dark = {
        "#282828", "#282828", "#282828", "#282828", "#282828", "#FFFFFF", "#CCCCCC", "#999999",
        "#88C0D0", "#A3BE8C", "#D08770", "#81A1C1", "#A3BE8C", "#EBCB8B", "#BF616A", "#88C0D0"};
    const std::array<const char*, 16> light = {
        "#FFFFFF", "#F0F0F0", "#FFFFFF", "#F5F5F5", "#E0E0E0", "#282828", "#555555", "#888888",
        "#5E81AC", "#A3BE8C", "#D08770", "#5E81AC", "#3FA47D", "#B08900", "#B23A48", "#5E81AC"};
    for (const bool dark_only : {true, false}) {
        CAPTURE(dark_only);
        ThemeData theme;
        theme.name = "Test";
        ModePalette& filled = dark_only ? theme.dark : theme.light;
        const auto& colors = dark_only ? dark : light;
        for (size_t i = 0; i < colors.size(); ++i) {
            filled.at(i) = colors[i];
        }
        CHECK(theme.supports_dark() == dark_only);
        CHECK(theme.supports_light() == !dark_only);
        CHECK(theme.get_mode_support() ==
              (dark_only ? ThemeModeSupport::DARK_ONLY : ThemeModeSupport::LIGHT_ONLY));
    }
}

TEST_CASE("parse_theme_json - legacy format falls back to the built-in theme",
          "[theme][dual-palette]") {
    const char* json = R"({"name": "Legacy Theme",
        "colors": {"bg_darkest": "#2E3440", "accent_primary": "#88C0D0"},
        "border_radius": 12})";

    auto theme = parse_theme_json(json, "legacy.json");

    // The configured default, not Nord (see get_builtin_fallback_theme).
    REQUIRE(theme.name == "HelixScreen");
    REQUIRE(theme.filename == helix::kDefaultTheme);
    REQUIRE(theme.is_valid());
}
