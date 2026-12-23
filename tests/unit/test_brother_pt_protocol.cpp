// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "brother_pt_protocol.h"

#include "../catch_amalgamated.hpp"

using namespace helix::label;
using helix::LabelBitmap;

TEST_CASE("Brother PT refuses unsupported widths and short or foreign status replies",
          "[label][brother-pt]") {
    for (int width : {0, 15, 36}) {
        CAPTURE(width);
        CHECK(brother_pt_get_tape_info(width) == nullptr);
    }
    CHECK_FALSE(brother_pt_label_size_for_tape(15).has_value());
    CHECK(brother_pt_build_raster(LabelBitmap(70, 100), 15).empty());

    const uint8_t short_reply[10] = {0x80};
    CHECK_FALSE(brother_pt_parse_status(short_reply, sizeof(short_reply)).valid);
    const uint8_t foreign[32] = {};
    CHECK_FALSE(brother_pt_parse_status(foreign, sizeof(foreign)).valid);
}

// Status request/parse/error

TEST_CASE("Brother PT status request command", "[label][brother-pt]") {
    auto cmd = brother_pt_build_status_request();
    REQUIRE(cmd.size() == 105);
    for (int i = 0; i < 100; i++) {
        REQUIRE(cmd[i] == 0x00);
    }
    REQUIRE(cmd[100] == 0x1B);
    REQUIRE(cmd[101] == 0x40);
    REQUIRE(cmd[102] == 0x1B);
    REQUIRE(cmd[103] == 0x69);
    REQUIRE(cmd[104] == 0x53);
}

// PackBits compression

TEST_CASE("Brother PT names each printer error", "[label][brother-pt]") {
    CHECK(brother_pt_error_string(BrotherPTMedia{}).empty());
    const std::pair<uint8_t, uint8_t> errors[] = {
        {0x04, 0}, {0x08, 0}, {0, 0x01}, {0, 0x10}, {0, 0x20}};
    for (const auto& [error1, error2] : errors) {
        CAPTURE(int(error1), int(error2));
        BrotherPTMedia media;
        media.error_info_1 = error1;
        media.error_info_2 = error2;
        CHECK_FALSE(brother_pt_error_string(media).empty());
    }
}

// Raster builder

TEST_CASE("Brother PT raster for a 12 mm label with one black dot", "[label][brother-pt]") {
    LabelBitmap bitmap(70, 3);
    bitmap.set_pixel(0, 1, true);

    std::vector<uint8_t> expected(100, 0x00); // invalidate
    const std::vector<uint8_t> rest{
        0x1B, 0x40,             // initialize
        0x1B, 0x69, 0x61, 0x01, // raster mode
        0x1B, 0x69, 0x7A, 0x86, 0x01, 12,   0,    3,    0,
        0,    0,    0,    0,                                  // laminated, 12 mm, 3 rows
        0x1B, 0x69, 0x4D, 0x00,                               // no auto-cut
        0x1B, 0x69, 0x4B, 0x08,                               // no chain printing
        0x1B, 0x69, 0x64, 50,   0x00,                         // feed margin
        0x4D, 0x02,                                           // PackBits
        0x5A,                                                 // blank row
        0x47, 0x06, 0x00, 0xF5, 0x00, 0x00, 0x20, 0xFE, 0x00, // mirrored to pin 98
        0x5A, 0x0C};                                          // blank row, print
    expected.insert(expected.end(), rest.begin(), rest.end());

    CHECK(brother_pt_build_raster(bitmap, 12) == expected);
}
