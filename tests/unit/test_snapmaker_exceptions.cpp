// tests/unit/test_snapmaker_exceptions.cpp
// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "snapmaker_exceptions.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::snapmaker;

TEST_CASE("every standing fault is read, not just the first", "[snapmaker][exceptions]") {
    // The list is read entry by entry; the array is never flattened into one
    // payload, which would lose everything after the first fault.
    nlohmann::json s = nlohmann::json::object();
    s["exception_manager"] = {{"exceptions",
                               {{{"id", 530},
                                 {"index", 0},
                                 {"code", 11},
                                 {"level", 3},
                                 {"message", "The plate has not been removed"},
                                 {"is_persistent", false}},
                                {{"id", 531},
                                 {"index", 0},
                                 {"code", 16},
                                 {"level", 2},
                                 {"message", "Cannot change while printing"},
                                 {"is_persistent", 1}}}}};
    auto v = read_active_exceptions(s);
    REQUIRE(v.size() == 2);
    REQUIRE(v[1].code.id == 531);
    REQUIRE(v[1].code.level == 2);
    REQUIRE(v[1].persistent == true);
}

TEST_CASE("a fault with a missing level or a text code keeps the firmware's message",
          "[snapmaker][exceptions]") {
    // A missing level reads 0, which maps to Cancel; a payload's shape is data, so a
    // string where a number belongs is skipped, never parsed.
    nlohmann::json s = nlohmann::json::object();
    s["exception_manager"] = {{"exceptions",
                               {{{"id", 999},
                                 {"index", 0},
                                 {"code", "0011"},
                                 {"message", "Firmware's own words"},
                                 {"is_persistent", true}}}}};
    const auto v = read_active_exceptions(s);
    REQUIRE(v.size() == 1);
    CHECK(v[0].message == "Firmware's own words");
    CHECK(v[0].code.code == 0);
    CHECK(v[0].code.level == 0);
    CHECK(severity_of(v[0].code.level) == ExceptionSeverity::Cancel);
    CHECK(v[0].persistent);
}
