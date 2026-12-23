// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "utils/decimal_parse.h"

#include <clocale>
#include <string>

#include "../catch_amalgamated.hpp"

using Catch::Approx;
using helix::parse_decimal;

namespace {

float parse(const std::string& s) {
    float value = -1.0f;
    const auto [ptr, ec] = parse_decimal(s.data(), s.data() + s.size(), value);
    REQUIRE(ec == std::errc{});
    REQUIRE(ptr == s.data() + s.size());
    return value;
}

} // namespace

TEST_CASE("parse_decimal - decimal point is always '.' regardless of the process locale",
          "[decimal_parse]") {
    std::string saved = std::setlocale(LC_NUMERIC, nullptr);
    const char* applied = std::setlocale(LC_NUMERIC, "de_DE.UTF-8");
    if (applied == nullptr) {
        WARN("de_DE.UTF-8 locale not installed; checking the unchanged process locale only");
    }
    // A comma-decimal locale would read "42,5" as 42.5 and stop "42.5" at the dot.
    CHECK(parse("42.5") == Approx(42.5f));
    std::string comma = "42,5";
    float value = 0.0f;
    const auto [ptr, ec] = parse_decimal(comma.data(), comma.data() + comma.size(), value);
    CHECK(ec == std::errc{});
    CHECK(ptr == comma.data() + 2); // the comma is never a decimal separator
    CHECK(value == Approx(42.0f));
    std::setlocale(LC_NUMERIC, saved.c_str());
}
