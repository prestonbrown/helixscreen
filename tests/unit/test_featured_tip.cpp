// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "featured_tip.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

TEST_CASE("featured_tip: lines mix with the tips unless the tile opts into replacing them",
          "[featured_tip]") {
    CHECK_FALSE(featured_tip::featured_only(nlohmann::json()));
    CHECK_FALSE(featured_tip::featured_only(nlohmann::json::object()));
    CHECK(featured_tip::featured_only(nlohmann::json::parse(R"({"featured_only": true})")));
    CHECK_FALSE(featured_tip::featured_only(nlohmann::json::parse(R"({"featured_only": false})")));
    CHECK_FALSE(featured_tip::featured_only(nlohmann::json::parse(R"({"featured_only": "yes"})")));
}
