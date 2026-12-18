// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_unit_colors.cpp
 * @brief A printed unit's colors: presets, their saved form, and the region layers they tint.
 */

#include "unit_colors.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using json = nlohmann::json;

TEST_CASE("unit colors: presets are named, keyed once, and set all three regions",
          "[unit-colors]") {
    std::set<std::string> ids;
    for (const UnitColorPreset& preset : unit_color_presets()) {
        CHECK(std::string(preset.name).size() > 0);
        CHECK(ids.insert(preset.id).second);
        const UnitColors colors = preset.colors();
        CHECK(colors.main == preset.main);
        CHECK(colors.accent == preset.accent);
        CHECK(colors.panels == preset.panels);
        CHECK(find_unit_color_preset(preset.id) == &preset);
    }
    CHECK(ids.size() >= 2);
    CHECK(find_unit_color_preset("no_such_preset") == nullptr);
}

TEST_CASE("unit colors: saved as hex by region, unset regions left out", "[unit-colors]") {
    UnitColors colors;
    CHECK(unit_colors_to_json(colors) == json::object());
    colors.set(UnitColorRegion::Main, 0x112233);
    colors.set(UnitColorRegion::Panels, 0xABCDEF);
    const json saved = unit_colors_to_json(colors);
    CHECK(saved == json{{"main", "#112233"}, {"panels", "#ABCDEF"}});
    CHECK(unit_colors_from_json(saved) == colors);
    CHECK_FALSE(unit_colors_from_json(saved).accent.has_value());

    // A color carrying alpha bits is kept as plain RGB, and clearing unsets it.
    colors.set(UnitColorRegion::Accent, 0xFF445566u);
    CHECK(colors.get(UnitColorRegion::Accent) == 0x445566u);
    colors.set(UnitColorRegion::Accent, std::nullopt);
    CHECK_FALSE(colors.get(UnitColorRegion::Accent).has_value());
}

TEST_CASE("unit colors: an unreadable region reads back unset", "[unit-colors]") {
    const json saved = {{"main", "not a color"}, {"accent", 42}, {"panels", "#00ff00"}};
    const UnitColors colors = unit_colors_from_json(saved);
    CHECK_FALSE(colors.main.has_value());
    CHECK_FALSE(colors.accent.has_value());
    CHECK(colors.panels == 0x00FF00u);
    CHECK(unit_colors_from_json(json::array()).empty());
}

TEST_CASE("unit colors: a drawing tints only the regions it bakes and the user colored",
          "[unit-colors]") {
    UnitColors colors;
    colors.main = 0x101010;
    colors.accent = 0xC02020;

    // No masks baked: the drawing stays as baked, whatever the user picked.
    CHECK(unit_color_layers(0, colors).empty());

    const uint8_t masks = unit_color_mask_bit(UnitArtDepth::Back, UnitColorRegion::Main) |
                          unit_color_mask_bit(UnitArtDepth::Back, UnitColorRegion::Panels) |
                          unit_color_mask_bit(UnitArtDepth::Front, UnitColorRegion::Main) |
                          unit_color_mask_bit(UnitArtDepth::Front, UnitColorRegion::Accent);
    // Nothing picked: no layers.
    CHECK(unit_color_layers(masks, UnitColors{}).empty());

    // Back before front, each depth in region order; panels have a mask but no color.
    const std::vector<UnitColorLayer> layers = unit_color_layers(masks, colors);
    REQUIRE(layers.size() == 3);
    CHECK(layers[0].stem == "back_main");
    CHECK(layers[0].color == 0x101010u);
    CHECK(layers[1].stem == "front_main");
    CHECK(layers[2].stem == "front_accent");
    CHECK(layers[2].depth == UnitArtDepth::Front);
    CHECK(layers[2].color == 0xC02020u);
}

TEST_CASE("unit colors: each depth and region has its own mask bit", "[unit-colors]") {
    std::set<int> bits;
    for (UnitArtDepth depth : {UnitArtDepth::Back, UnitArtDepth::Front})
        for (UnitColorRegion region : kUnitColorRegions)
            CHECK(bits.insert(unit_color_mask_bit(depth, region)).second);
    CHECK(bits.size() == 6);
}

TEST_CASE("unit colors: a part takes its region's pick at its own lightness", "[unit-colors]") {
    // The region's own color, and anything lighter, shows the pick as picked.
    CHECK(unit_color_shade(0x3d8868, 0x3d8868, 0xC02020) == 0xC02020u);
    CHECK(unit_color_shade(0xffffff, 0x3d8868, 0xC02020) == 0xC02020u);
    // Half the region's lightness shows the pick at half.
    CHECK(unit_color_shade(0x404040, 0x808080, 0xC02080) == 0x601040u);
    CHECK(unit_color_shade(0x000000, 0x808080, 0xC02080) == 0x000000u);
}

TEST_CASE("unit colors: a part keeps its own color unless its region is picked", "[unit-colors]") {
    const uint32_t region_colors[3] = {0x808080, 0xd9bc6a, 0x3d8868};
    UnitColors colors;
    colors.main = 0xC02080;

    CHECK(unit_color_part(0x404040, -1, region_colors, colors) == 0x404040u);
    CHECK(unit_color_part(0x404040, 3, region_colors, colors) == 0x404040u);
    CHECK(unit_color_part(0x1f5a3e, 2, region_colors, colors) == 0x1f5a3eu);
    CHECK(unit_color_part(0x404040, 0, region_colors, colors) == 0x601040u);
    CHECK(unit_color_part(0x404040, 0, region_colors, UnitColors{}) == 0x404040u);
}
