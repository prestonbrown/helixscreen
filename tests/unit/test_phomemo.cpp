// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "phomemo_printer.h"

#include <filesystem>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"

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
