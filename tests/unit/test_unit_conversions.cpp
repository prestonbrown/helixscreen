// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "unit_conversions_json.h"

#include "../catch_amalgamated.hpp"

using namespace helix::units;
using json = nlohmann::json;

TEST_CASE("unit conversions scale each way, truncating or rounding as each needs",
          "[unit_conversions][temperature][percent][length][speed]") {
    using Convert = double (*)(double);
    const Convert to_deci = [](double v) { return static_cast<double>(to_decidegrees(v)); };
    const Convert from_deci = [](double v) { return from_decidegrees(static_cast<int>(v)); };
    const Convert to_pct = [](double v) { return static_cast<double>(to_percent(v)); };
    const Convert from_pct = [](double v) { return from_percent(static_cast<int>(v)); };
    const Convert to_cmm = [](double v) { return static_cast<double>(to_centimm(v)); };
    const Convert from_cmm = [](double v) { return from_centimm(static_cast<int>(v)); };
    const Convert speed = [](double v) { return static_cast<double>(speed_factor_to_percent(v)); };
    const Convert per_min = [](double v) {
        return static_cast<double>(mm_per_sec_to_mm_per_min(v));
    };
    struct Case {
        const char* name;
        Convert convert;
        double input;
        double expected;
    };
    const Case cases[] = {
        {"to_decidegrees zero", to_deci, 0.0, 0},
        {"to_decidegrees", to_deci, 210.7, 2107},
        {"to_decidegrees truncates", to_deci, 25.15, 251},
        {"to_decidegrees truncates, not rounds", to_deci, 25.99, 259},
        {"to_decidegrees negative", to_deci, -10.0, -100},
        {"to_decidegrees small negative", to_deci, -0.5, -5},
        {"from_decidegrees", from_deci, 255, 25.5},
        {"from_decidegrees negative", from_deci, -100, -10.0},
        {"to_percent", to_pct, 0.75, 75},
        {"to_percent over 100", to_pct, 1.5, 150},
        {"to_percent small rounds to zero", to_pct, 0.001, 0},
        {"to_percent 0.8999999999 rounds up", to_pct, 0.8999999999, 90},
        {"to_percent 89.5 rounds up", to_pct, 0.895, 90},
        {"to_percent 89.4 rounds down", to_pct, 0.894, 89},
        {"to_percent 0.5 rounds up", to_pct, 0.005, 1},
        {"to_percent 0.4 rounds down", to_pct, 0.004, 0},
        {"from_percent", from_pct, 150, 1.5},
        {"to_centimm", to_cmm, 10.5, 1050},
        {"to_centimm truncates", to_cmm, 0.001, 0},
        {"to_centimm negative", to_cmm, -1.0, -100},
        {"from_centimm", from_cmm, 125, 1.25},
        {"from_centimm negative", from_cmm, -100, -1.0},
        {"speed factor", speed, 0.5, 50},
        {"speed factor overdrive", speed, 1.5, 150},
        {"mm/s to mm/min", per_min, 0.5, 30},
        {"mm/s to mm/min large", per_min, 100.0, 6000},
    };
    for (const auto& c : cases) {
        CAPTURE(c.name);
        CHECK(c.convert(c.input) == c.expected);
    }
}

TEST_CASE("json_to_* convert a numeric field and fall back to the default otherwise",
          "[unit_conversions][json]") {
    using Reader = int (*)(const json&, const char*, int);
    struct Case {
        const char* name;
        Reader read;
        double value;
        int converted;
    };
    const Case cases[] = {
        {"decidegrees", json_to_decidegrees, 25.5, 255},
        {"percent", json_to_percent, 0.75, 75},
        {"centimm", json_to_centimm, 1.25, 125},
    };
    for (const auto& c : cases) {
        CAPTURE(c.name);
        REQUIRE(c.read(json{{"v", c.value}}, "v", -1) == c.converted);
        REQUIRE(c.read(json{{"other", 1}}, "v", -1) == -1);
        REQUIRE(c.read(json{{"v", "hot"}}, "v", -1) == -1);
        REQUIRE(c.read(json{{"v", nullptr}}, "v", -1) == -1);
        for (const json& not_object : {json::array({1, 2}), json(42), json(nullptr), json("s")}) {
            REQUIRE(c.read(not_object, "v", -1) == -1);
        }
    }
    REQUIRE(json_to_decidegrees(json::object(), "v") == 0);
}
