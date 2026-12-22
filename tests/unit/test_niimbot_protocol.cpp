// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "niimbot_protocol.h"

#include <cstring>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::label;

TEST_CASE("niimbot_build_packet frames cmd, length, data and XOR checksum", "[niimbot][protocol]") {
    const uint8_t data[] = {0x00, 0x64, 0x01, 0x80}; // page size: height=100, width=384
    CHECK(niimbot_build_packet(NiimbotCmd::SetPageSize, data, 4) ==
          std::vector<uint8_t>{0x55, 0x55, 0x13, 0x04, 0x00, 0x64, 0x01, 0x80, 0xF2, 0xAA, 0xAA});

    // With no data the checksum is the command byte.
    const auto page_start = static_cast<uint8_t>(NiimbotCmd::PageStart);
    CHECK(niimbot_build_packet(NiimbotCmd::PageStart, nullptr, 0) ==
          std::vector<uint8_t>{0x55, 0x55, page_start, 0x00, page_start, 0xAA, 0xAA});
}

TEST_CASE("niimbot_build_print_job sends setup, rows and PageEnd in order", "[niimbot][protocol]") {
    LabelBitmap bmp(8, 12); // black first and last rows, ten blank rows between
    memset(bmp.row_data(0), 0xFF, bmp.row_byte_width());
    memset(bmp.row_data(11), 0xFF, bmp.row_byte_width());
    LabelSize size{"15x30mm", 96, 231, 203, 0x01, 15, 30};

    auto job = niimbot_build_print_job(bmp, size);

    REQUIRE(job.total_rows == 12);
    using C = NiimbotCmd;
    // PrintEnd is not in the list: it is sent after polling PrintStatus.
    const std::vector<C> expected = {C::SetDensity,     C::SetLabelType,   C::PrintStart,
                                     C::PrintClear,     C::PageStart,      C::SetPageSize,
                                     C::SetQuantity,    C::PrintBitmapRow, C::PrintEmptyRow,
                                     C::PrintBitmapRow, C::PageEnd};
    std::vector<C> sent;
    for (const auto& pkt : job.packets) {
        sent.push_back(static_cast<C>(pkt[2]));
    }
    REQUIRE(sent == expected);
    // PrintEmptyRow payload: [row_hi, row_lo, repeat]
    const std::vector<uint8_t> empty(job.packets[8].begin() + 3, job.packets[8].begin() + 7);
    CHECK(empty == std::vector<uint8_t>{0x03, 0x00, 0x01, 0x0A});
}

// Label sizes

TEST_CASE("niimbot_b21_sizes - returns valid sizes", "[niimbot][protocol]") {
    auto sizes = niimbot_b21_sizes();
    REQUIRE(!sizes.empty());
    for (const auto& s : sizes) {
        REQUIRE(s.dpi == 203);
        REQUIRE(s.width_px > 0);
        REQUIRE(s.height_px > 0);
    }
}

TEST_CASE("niimbot_d11_sizes - returns valid sizes", "[niimbot][protocol]") {
    auto sizes = niimbot_d11_sizes();
    REQUIRE(!sizes.empty());
    for (const auto& s : sizes) {
        REQUIRE(s.dpi == 203);
        REQUIRE(s.width_px == 96); // D11 printhead
    }
}
