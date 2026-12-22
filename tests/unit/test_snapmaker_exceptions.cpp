// tests/unit/test_snapmaker_exceptions.cpp
// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "snapmaker_exceptions.h"

#include <array>
#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::snapmaker;

TEST_CASE("only a four-part code decodes, as level-id-index-code", "[snapmaker][exceptions]") {
    struct Row {
        const char* text;
        std::optional<std::array<int, 4>> want;
    };
    const Row rows[] = {
        {"0003-0530-0000-0011", {{3, 530, 0, 11}}},
        {"!! Error 0003-0530-0000-0011 The plate has not been removed", {{3, 530, 0, 11}}},
        {"!! Must home Z axis first", std::nullopt},
        {"", std::nullopt},
        // The 3-part basic form has no level: reading it as one would shift every field.
        {"0530-0000-0011", std::nullopt},
        {"0003-0530-0000-0011-abcd", std::nullopt},
    };
    for (const Row& r : rows) {
        CAPTURE(r.text);
        const auto c = decode_exception_code(r.text);
        REQUIRE(c.has_value() == r.want.has_value());
        if (c) {
            CHECK(std::array<int, 4>{c->level, c->id, c->index, c->code} == *r.want);
        }
    }
}

TEST_CASE("an unknown code has no message rather than a wrong one", "[snapmaker][exceptions]") {
    // A wrong-but-confident message is worse than falling back to the
    // firmware's own text.
    ExceptionCode unknown{3, 999, 0, 0};
    REQUIRE(exception_message(unknown).empty());
}

TEST_CASE("levels map to what the firmware will do", "[snapmaker][exceptions]") {
    REQUIRE(severity_of(1) == ExceptionSeverity::Informational);
    REQUIRE(severity_of(2) == ExceptionSeverity::Pause);
    REQUIRE(severity_of(3) == ExceptionSeverity::Cancel);
    REQUIRE(severity_of(99) == ExceptionSeverity::Cancel); // unknown: assume the worst
}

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
