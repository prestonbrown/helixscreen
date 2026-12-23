// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_profile_state.h"
#include "z_offset_utils.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

using namespace helix::zoffset;

TEST_CASE("format_delta and format_offset sign their millimeters", "[zoffset][format]") {
    struct Row {
        void (*format)(int, char*, size_t);
        int microns;
        const char* text;
    };
    const Row rows[] = {
        {format_delta, 0, ""}, // nothing to report
        {format_delta, 50, "+0.050mm"},
        {format_delta, -25, "-0.025mm"},
        {format_delta, 1500, "+1.500mm"},
        {format_offset, 0, "+0.000mm"},
        {format_offset, 100, "+0.100mm"},
        {format_offset, -250, "-0.250mm"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.microns, row.text);
        char buf[32] = "garbage";
        row.format(row.microns, buf, sizeof(buf));
        CHECK(std::string(buf) == row.text);
    }
}

TEST_CASE("step_microns: each baby-step in microns, the default for a bad index",
          "[zoffset][z_adjuster]") {
    CHECK(helix::zoffset::step_microns(0) == 50);
    CHECK(helix::zoffset::step_microns(1) == 25);
    CHECK(helix::zoffset::step_microns(2) == 10);
    CHECK(helix::zoffset::step_microns(3) == 5);
    CHECK(helix::zoffset::step_microns(-1) == 10);
    CHECK(helix::zoffset::step_microns(4) == 10);
}
