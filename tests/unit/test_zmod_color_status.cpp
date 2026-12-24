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
