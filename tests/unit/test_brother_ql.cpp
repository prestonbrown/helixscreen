// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "brother_ql_printer.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("BrotherQLPrinter::build_raster_commands for a 29mm label with one black dot",
          "[label]") {
    auto bitmap = helix::LabelBitmap::create(306, 3, 300);
    bitmap.set_pixel(0, 1, true);
    const auto size = helix::BrotherQLPrinter::supported_sizes_static()[0]; // 29mm continuous

    std::vector<uint8_t> expected(200, 0x00);                 // invalidate
    const std::vector<uint8_t> header{0x1B, 0x40,             // initialize
                                      0x1B, 0x69, 0x61, 0x01, // raster mode
                                      0x1B, 0x69, 0x7A, 0x86, 0x0A, 29, 0,
                                      3,    0,    0,    0,    0,    0, // continuous, 29 mm, 3 rows
                                      0x1B, 0x69, 0x4D, 0x40,          // auto-cut
                                      0x1B, 0x69, 0x41, 0x01,          // cut every label
                                      0x1B, 0x69, 0x4B, 0x08,          // expanded mode
                                      0x1B, 0x69, 0x64, 0x00, 0x00,    // no margins
                                      0x4D, 0x00,                      // no compression
                                      0x5A, 0x67, 0x00, 90};           // blank row, data row
    expected.insert(expected.end(), header.begin(), header.end());
    // The row is mirrored (x=0 lands on dot 305) and left-justified in its 90 bytes.
    std::vector<uint8_t> row(90, 0x00);
    row[38] = 0x40;
    expected.insert(expected.end(), row.begin(), row.end());
    expected.insert(expected.end(), {0x5A, 0x1A});

    CHECK(helix::BrotherQLPrinter::build_raster_commands(bitmap, size) == expected);
}
