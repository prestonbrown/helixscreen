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

// The grammar is std::from_chars<float>'s without exponents: only a leading '-', and
// a refused or out-of-range text leaves the value alone.
TEST_CASE("parse_decimal - what is read, how far, and with what error", "[decimal_parse]") {
    const std::errc ok{};
    const std::errc invalid = std::errc::invalid_argument;
    struct Row {
        std::string text;
        std::errc ec;
        size_t consumed;
        float value; // 7 is the value going in
    };
    const Row rows[] = {
        {"0", ok, 1, 0.0f},
        {"42", ok, 2, 42.0f},
        {"42.5", ok, 4, 42.5f},
        {"-42.5", ok, 5, -42.5f},
        {"0.001", ok, 5, 0.001f},
        {"45.", ok, 3, 45.0f},
        {"45xyz", ok, 2, 45.0f},
        {"1e2", ok, 1, 1.0f},
        {"", invalid, 0, 7.0f},
        {"-", invalid, 0, 7.0f},
        {"xyz", invalid, 0, 7.0f},
        {"+42", invalid, 0, 7.0f},
        {"+", invalid, 0, 7.0f},
        {std::string(400, '9'), std::errc::result_out_of_range, 400, 7.0f},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text);
        float value = 7.0f;
        const auto [ptr, ec] =
            parse_decimal(row.text.data(), row.text.data() + row.text.size(), value);
        CHECK(ec == row.ec);
        CHECK(ptr == row.text.data() + row.consumed);
        CHECK(value == Approx(row.value));
    }
}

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
