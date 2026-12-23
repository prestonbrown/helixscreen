// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "brother_pt_protocol.h"

#include "../catch_amalgamated.hpp"

using namespace helix::label;
using helix::LabelBitmap;

TEST_CASE("Brother PT tape widths give their pins, margin and label size", "[label][brother-pt]") {
    struct Row {
        int width_mm, pins, margin;
        const char* name;
    };
    const Row row =
        GENERATE(Row{4, 24, 52, "3.5mm"}, Row{6, 32, 48, "6mm"}, Row{9, 50, 39, "9mm"},
                 Row{12, 70, 29, "12mm"}, Row{18, 112, 8, "18mm"}, Row{24, 128, 0, "24mm"});
    INFO(row.name);
    const auto* info = brother_pt_get_tape_info(row.width_mm);
    REQUIRE(info != nullptr);
    CHECK(info->width_mm == row.width_mm);
    CHECK(info->printable_pins == row.pins);
    CHECK(info->left_margin_pins == row.margin);
    const auto size = brother_pt_label_size_for_tape(row.width_mm);
    REQUIRE(size.has_value());
    CHECK(size->name == row.name);
    CHECK(size->width_px == row.pins);
    CHECK(size->height_px == 0);
    CHECK(size->dpi == 180);
    CHECK(size->width_mm == row.width_mm);
}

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

TEST_CASE("Brother PT parse status reads the tape and the error bytes", "[label][brother-pt]") {
    struct Row {
        uint8_t error1, width, media_type, status_type;
    };
    // A 12 mm laminated tape, and no tape at all.
    const Row row = GENERATE(Row{0x00, 12, 0x01, 0x00}, Row{0x01, 0, 0x00, 0x02});
    uint8_t response[32] = {};
    response[0] = 0x80;
    response[8] = row.error1;
    response[10] = row.width;
    response[11] = row.media_type;
    response[18] = row.status_type;

    const auto media = brother_pt_parse_status(response, sizeof(response));
    REQUIRE(media.valid);
    CHECK(media.width_mm == row.width);
    CHECK(media.media_type == row.media_type);
    CHECK(media.status_type == row.status_type);
    CHECK(media.error_info_1 == row.error1);
    CHECK(media.error_info_2 == 0);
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

TEST_CASE("Brother PT PackBits encodes runs and literals", "[label][brother-pt]") {
    struct Row {
        std::vector<uint8_t> in, out;
    };
    std::vector<uint8_t> unique, unique_out{15};
    for (int i = 0; i < 16; i++) {
        unique.push_back(static_cast<uint8_t>(i));
        unique_out.push_back(static_cast<uint8_t>(i));
    }
    std::vector<uint8_t> mixed{0x01, 0x02, 0x03, 0x04};
    mixed.insert(mixed.end(), 12, 0xFF);
    const Row rows[] = {{std::vector<uint8_t>(16, 0x00), {0xF1, 0x00}},
                        {unique, unique_out},
                        {mixed, {0x03, 0x01, 0x02, 0x03, 0x04, 0xF5, 0xFF}}};
    for (const Row& row : rows) {
        CAPTURE(row.in);
        CHECK(brother_pt_packbits_compress(row.in.data(), row.in.size()) == row.out);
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
