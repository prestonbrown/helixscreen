// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "favorite_macro_config.h"

#include <cstdint>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::favorite_macro_config_from_json;
using helix::favorite_macro_config_to_json;
using helix::FavoriteMacroConfig;

TEST_CASE("favorite macro config round-trips all fields", "[macro][favorite_config]") {
    FavoriteMacroConfig c;
    c.macro = "BED_MESH_CALIBRATE";
    c.icon = "wrench";
    c.color = 0x7B1FA2;
    c.require_confirmation = false;

    auto j = favorite_macro_config_to_json(c);
    auto back = favorite_macro_config_from_json(j);

    REQUIRE(back.macro == "BED_MESH_CALIBRATE");
    REQUIRE(back.icon == "wrench");
    REQUIRE(back.color == 0x7B1FA2u);
    REQUIRE(back.require_confirmation == false);
}

// Confirmation defaults ON: a wrong default silently disarms every existing macro button.
// "skip_param_prompt" is the inverse spelling, still read from preset assets and hand edits.
TEST_CASE("favorite macro config reads saved json", "[macro][favorite_config]") {
    struct Row {
        const char* name;
        const char* json;
        const char* macro;
        uint32_t color;
        bool confirm;
    };
    const Row rows[] = {
        {"empty object", "{}", "", 0, true},
        {"no confirmation key", R"({"macro": "G28", "icon": "home"})", "G28", 0, true},
        {"wrong types", R"({"macro": 42, "require_confirmation": "yes"})", "", 0, true},
        {"negative color", R"({"macro": "G28", "color": -5})", "G28", 0, true},
        {"legacy true", R"({"skip_param_prompt": true})", "", 0, false},
        {"legacy false", R"({"skip_param_prompt": false})", "", 0, true},
        {"legacy wrong type", R"({"skip_param_prompt": "yes"})", "", 0, true},
        {"new key wins", R"({"skip_param_prompt": true, "require_confirmation": true})", "", 0,
         true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const auto c = favorite_macro_config_from_json(nlohmann::json::parse(row.json));
        CHECK(c.macro == row.macro);
        CHECK(c.color == row.color);
        CHECK(c.require_confirmation == row.confirm);
    }
}

TEST_CASE("favorite macro config writes only what differs, in the new spelling",
          "[macro][favorite_config]") {
    FavoriteMacroConfig plain;
    plain.macro = "G28";
    const auto j = favorite_macro_config_to_json(plain);
    CHECK(j.contains("macro"));
    CHECK_FALSE(j.contains("icon"));
    CHECK_FALSE(j.contains("color"));
    CHECK_FALSE(j.contains("require_confirmation"));

    const auto converted = favorite_macro_config_to_json(favorite_macro_config_from_json(
        nlohmann::json{{"macro", "PURGE"}, {"skip_param_prompt", true}}));
    CHECK_FALSE(converted.contains("skip_param_prompt"));
    REQUIRE(converted.contains("require_confirmation"));
    CHECK(converted["require_confirmation"] == false);
}
