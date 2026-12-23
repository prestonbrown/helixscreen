// SPDX-License-Identifier: GPL-3.0-or-later

#include "zmod_color_status.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

TEST_CASE("zmod_color slots are indexed by ID, unset and malformed ones left out", "[zmod_color]") {
    const json obj = {{"slots", json::array({{{"ID", "2"}, {"Material", "PETG"}, {"HEX", "0ACC38"}},
                                             {{"ID", 1}, {"Material", "PLA"}, {"HEX", "FFFFFF"}},
                                             {{"ID", "3"}, {"Material", "?"}, {"HEX", ""}},
                                             {{"ID", "0"}, {"Material", "PLA"}},
                                             {{"ID", "5"}, {"Material", "PLA"}},
                                             {{"ID", "x"}, {"Material", "PLA"}},
                                             "not an object"})}};
    auto slots = zmod_color::parse_slots(obj, 4);
    REQUIRE(slots.has_value());
    REQUIRE(slots->size() == 4);
    REQUIRE(((*slots)[0] && (*slots)[1] && (*slots)[2]));
    CHECK((*slots)[0]->material == "PLA");
    CHECK((*slots)[1]->material == "PETG");
    CHECK((*slots)[1]->hex == "0ACC38");
    CHECK((*slots)[2]->material.empty()); // zmod_color's '?'
    CHECK_FALSE((*slots)[3].has_value());
}

TEST_CASE("A zmod_color frame without slots is no news", "[zmod_color]") {
    CHECK_FALSE(zmod_color::parse_slots(json{{"active_tool_id", 2}}, 4).has_value());
    CHECK_FALSE(zmod_color::parse_palette(json{{"active_tool_id", 2}}).has_value());
    CHECK_FALSE(zmod_color::parse_valid_types(json{{"active_tool_id", 2}}).has_value());
}

TEST_CASE("zmod_color palette keeps firmware index order", "[zmod_color]") {
    const json obj = {{"palette", json::array({"FFFFFF", "fef043", "junk", "161616"})}};
    auto palette = zmod_color::parse_palette(obj);
    REQUIRE(palette.has_value());
    REQUIRE(palette->size() == 3);
    CHECK((*palette)[0] == std::pair<int, std::uint32_t>{0, 0xFFFFFF});
    CHECK((*palette)[1] == std::pair<int, std::uint32_t>{1, 0xFEF043});
    CHECK((*palette)[2] == std::pair<int, std::uint32_t>{3, 0x161616});
}

TEST_CASE("zmod_color valid_types drops the '?' sentinel", "[zmod_color]") {
    const json obj = {{"valid_types", json::array({"PLA", "PETG", "?"})}};
    auto types = zmod_color::parse_valid_types(obj);
    REQUIRE(types.has_value());
    CHECK(*types == std::vector<std::string>{"PLA", "PETG"});
}
