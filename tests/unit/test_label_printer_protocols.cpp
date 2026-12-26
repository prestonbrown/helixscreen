// SPDX-License-Identifier: GPL-3.0-or-later

#include "niimbot_protocol.h"
#include "phomemo_printer.h"
#include "tspl_protocol.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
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

TEST_CASE("PhomemoPrinter::build_raster_commands writes the whole stream", "[label]") {
    // 16x2: two bytes per row, the leftmost pixel in the high bit
    auto bitmap = helix::LabelBitmap::create(16, 2, 203);
    bitmap.set_pixel(0, 0, true);
    bitmap.set_pixel(7, 0, true);
    bitmap.set_pixel(15, 1, true);

    const uint8_t media = GENERATE(0x0A, 0x0B); // gap labels, continuous
    CAPTURE(static_cast<int>(media));
    const helix::LabelSize size{"test", 16, 2, 203, media, 25, 10};

    const std::vector<uint8_t> expected = {
        0x1B, 0x4E, 0x0D,  0x03,                         // speed
        0x1B, 0x4E, 0x04,  0x0A,                         // density
        0x1F, 0x11, media,                               // media type
        0x1D, 0x76, 0x30,  0x00, 0x02, 0x00, 0x02, 0x00, // GS v 0, bytes per row, rows
        0x81, 0x00, 0x00,  0x01,                         // raster
        0x1F, 0xF0, 0x05,  0x00, 0x1F, 0xF0, 0x03, 0x00  // finalize, feed to gap
    };
    CHECK(helix::PhomemoPrinter::build_raster_commands(bitmap, size) == expected);
}

TEST_CASE("tspl_build_job writes the whole job with inverted bits", "[label][tspl]") {
    // 12 px wide: the four padding bits of the second byte must come out white (1)
    auto bitmap = helix::LabelBitmap::create(12, 2, 203);
    bitmap.set_pixel(0, 0, true);
    bitmap.set_pixel(11, 1, true);
    const helix::LabelSize size{"50x30mm", 12, 2, 203, 0x0A, 50, 30};

    std::string expected = "SIZE 50 mm, 30 mm\r\nGAP 2 mm, 0 mm\r\nDIRECTION 0\r\nDENSITY 10\r\n"
                           "SET RIBBON OFF\r\nCLS\r\nBITMAP 0,0,2,2,0,";
    expected += "\x7F\xFF\xFF\xEF";
    expected += "\r\nPRINT 1\r\n";

    const auto job = tspl_build_job(bitmap, size);
    CHECK(std::string(job.begin(), job.end()) == expected);
}

TEST_CASE("PhomemoPrinter::read_sysfs_usb_id never throws on a bad sysfs value",
          "[label][usb-detect]") {
    // A device unplugged mid-read leaves idVendor empty; the reader runs on a
    // detached print thread, where a throw is std::terminate.
    const auto dir = std::filesystem::temp_directory_path() / "helix_phomemo_sysfs";
    std::filesystem::create_directories(dir);
    auto write = [&](const std::string& name, const std::string& content) {
        std::ofstream(dir / name) << content;
        return (dir / name).string();
    };

    CHECK(helix::PhomemoPrinter::read_sysfs_usb_id(write("ok", "0493\n")) == 0x0493);
    CHECK(helix::PhomemoPrinter::read_sysfs_usb_id((dir / "missing").string()) == 0);
    CHECK(helix::PhomemoPrinter::read_sysfs_usb_id(write("empty", "")) == 0);
    CHECK(helix::PhomemoPrinter::read_sysfs_usb_id(write("junk", "zz\n")) == 0);
    CHECK(helix::PhomemoPrinter::read_sysfs_usb_id(write("wide", "12345\n")) == 0);

    std::filesystem::remove_all(dir);
}
