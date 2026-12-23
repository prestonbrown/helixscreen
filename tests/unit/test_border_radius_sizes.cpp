// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/unique_temp_dir.h"
#include "border_radius_sizes.h"
#include "theme_loader.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("BorderRadiusSizes: Full rounds buttons but stops surfaces at Pill", "[theme]") {
    // A near-square dialog at radius 9999 renders as a circle, clipping its content.
    for (const char* bp : {"_micro", "_tiny", "_medium", "_xxlarge"}) {
        CAPTURE(bp);
        REQUIRE(BorderRadiusSizes::button_pixels(7, bp) == 9999);
        REQUIRE(BorderRadiusSizes::pixels(7, bp) == BorderRadiusSizes::pixels(6, bp));
        REQUIRE(BorderRadiusSizes::button_pixels(4, bp) == BorderRadiusSizes::pixels(4, bp));
    }
}

TEST_CASE("Theme JSON reads border_radius_size, migrating an old border_radius to the nearest",
          "[theme]") {
    struct Row {
        const char* field;
        int size_index;
    };
    const Row row = GENERATE(Row{R"("border_radius": 0)", 0}, Row{R"("border_radius": 12)", 3},
                             Row{R"("border_radius": 40)", 7}, // the old maximum reads as "Full"
                             Row{R"("border_radius": 9)", 2}, Row{R"("border_radius": 3)", 1},
                             Row{R"("border_radius": 14)", 3}, // a tie takes the first, "Soft"
                             Row{R"("border_radius": 1)", 0}, Row{R"("border_radius": 2)", 0},
                             Row{R"("border_radius_size": 5)", 5});
    INFO(row.field);
    const std::string json = std::string(R"({
        "name": "Test Theme",
        "dark": {
            "screen_bg": "#2e3440", "overlay_bg": "#3b4252", "card_bg": "#434c5e",
            "elevated_bg": "#4c566a", "border": "#4c566a", "text": "#eceff4",
            "text_muted": "#d8dee9", "text_subtle": "#a5b1c2", "primary": "#88c0d0",
            "secondary": "#81a1c1", "tertiary": "#5e81ac", "info": "#88c0d0",
            "success": "#a3be8c", "warning": "#ebcb8b", "danger": "#bf616a",
            "focus": "#8fbcbb"
        },
        )") + row.field + "}";
    CHECK(helix::parse_theme_json(json, "test.json").properties.border_radius_size ==
          row.size_index);
}

TEST_CASE("Theme JSON save: writes border_radius_size, not raw border_radius", "[theme]") {
    auto theme = helix::get_builtin_fallback_theme();
    theme.properties.border_radius_size = 4;

    helix::test::ScopedTempDir dir("test_theme_save");
    const std::string tmp = dir.file("theme.json");
    REQUIRE(helix::save_theme_to_file(theme, tmp));

    auto reloaded = helix::load_theme_from_file(tmp);
    REQUIRE(reloaded.properties.border_radius_size == 4);
}
