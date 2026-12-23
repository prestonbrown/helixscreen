// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_activity.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("scale_day_bars scales to the tallest day", "[print_activity]") {
    using A = std::array<double, kActivityDays>;
    using B = std::array<int, kActivityDays>;
    CHECK(scale_day_bars(A{0, 0, 0, 0, 0, 0, 0}) == B{0, 0, 0, 0, 0, 0, 0});
    CHECK(scale_day_bars(A{1, 2, 4, 0, 0, 0, 8}) == B{13, 25, 50, 0, 0, 0, 100});
    CHECK(scale_day_bars(A{0.01, 0, 0, 0, 0, 0, 10}) == B{6, 0, 0, 0, 0, 0, 100});
}

TEST_CASE("format_print_hours", "[print_activity]") {
    CHECK(format_print_hours(0) == "0 h");
    CHECK(format_print_hours(-3) == "0 h");
    CHECK(format_print_hours(0.004) == "1 min");
    CHECK(format_print_hours(0.75) == "45 min");
    CHECK(format_print_hours(0.999) == "1 h");
    CHECK(format_print_hours(1.0) == "1 h");
    CHECK(format_print_hours(2.54) == "2.5 h");
    CHECK(format_print_hours(2.04) == "2 h");
    CHECK(format_print_hours(9.96) == "10 h");
    CHECK(format_print_hours(23.4) == "23 h");
    CHECK(format_print_hours(1204.6) == "1205 h");
}

TEST_CASE("print counts, filament lengths and the lifetime line format", "[print_activity]") {
    constexpr uint64_t k412Hours = 412 * 3600;
    const std::pair<std::string, const char*> rows[] = {
        {format_print_count(0), "0 prints"},
        {format_print_count(1), "1 print"},
        {format_print_count(128), "128 prints"},
        {format_filament_meters(0), ""},
        {format_filament_meters(-5), ""},
        {format_filament_meters(30), "0.1 m"},
        {format_filament_meters(2540), "2.5 m"},
        {format_filament_meters(2040), "2 m"},
        {format_filament_meters(9960), "10 m"},
        {format_filament_meters(412300), "412 m"},
        {format_filament_meters(12345678), "12346 m"},
        {format_lifetime_line({128, k412Hours, 412300.0}, true), "128 prints · 412 h · 412 m"},
        {format_lifetime_line({128, k412Hours, 412300.0}, false), "128 prints · 412 h"},
        {format_lifetime_line({128, k412Hours, 0.0}, true), "128 prints · 412 h"},
    };
    for (const auto& [got, want] : rows) {
        CHECK(got == want);
    }
}
