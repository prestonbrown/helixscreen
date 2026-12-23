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
