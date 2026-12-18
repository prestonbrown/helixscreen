// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_crash_map_lines.cpp
 * @brief The crash record's `map:` lines: one per /proc/self/maps line, each whole.
 *
 * A maps file longer than one read has a line cut by the end of that read. It
 * must still reach the record as one line, because a resolver matches a frame
 * address against the address range at the start of each line.
 */

#include "system/crash_handler.h"

#include <algorithm>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

namespace {

namespace fs = std::filesystem;

/// Runs the maps text through copy_map_lines() and returns what it wrote.
std::string map_lines(const std::string& maps_text) {
    const fs::path dir = fs::temp_directory_path() /
                         ("helix_map_lines_" + std::to_string(static_cast<long>(::getpid())));
    fs::create_directories(dir);
    const fs::path maps_path = dir / "maps";
    const fs::path record_path = dir / "record";
    {
        std::ofstream ofs(maps_path, std::ios::binary);
        ofs << maps_text;
    }
    const int maps_fd = ::open(maps_path.c_str(), O_RDONLY);
    REQUIRE(maps_fd >= 0);
    const int record_fd = ::open(record_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    REQUIRE(record_fd >= 0);

    crash_handler::detail::copy_map_lines(maps_fd, record_fd);

    ::close(maps_fd);
    ::close(record_fd);

    std::string written;
    {
        std::ifstream ifs(record_path, std::ios::binary);
        written.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
    }
    fs::remove_all(dir);
    return written;
}

/// A maps line with a path of `pad` letters: 49 fixed bytes, then the padding.
std::string mapping(int index, int pad) {
    const std::string lo = std::to_string(0x10000u * static_cast<unsigned>(index + 1));
    return lo + "-" + lo + " r-xp 00000000 08:01 " + std::to_string(index) + "   /lib/lib" +
           std::string(static_cast<size_t>(pad), 'x') + ".so\n";
}

std::string with_map_prefix(const std::string& lines) {
    std::string expected;
    std::string::size_type start = 0;
    while (start < lines.size()) {
        const std::string::size_type end = lines.find('\n', start);
        expected += "map:";
        expected += lines.substr(start, end == std::string::npos ? end : end - start);
        expected += "\n";
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
    return expected;
}

} // namespace

TEST_CASE("Crash: a map line cut by the end of a read is written once, whole",
          "[telemetry][crash][map_lines]") {
    // Several reads' worth of lines. No two neighbors share a length, so the
    // end of a read cannot fall on a line break.
    std::string maps;
    for (int i = 0; i < 400; ++i) {
        maps += mapping(i, i % 61);
    }
    REQUIRE(maps.size() > 3 * 8192);

    const std::string written = map_lines(maps);

    CHECK(written == with_map_prefix(maps));
}

TEST_CASE("Crash: a maps file with no newline on its last line keeps that line",
          "[telemetry][crash][map_lines]") {
    CHECK(map_lines("7f000-7f100 r--p 00000000 08:01 1   /lib/ld.so\n7f200-7f300 r-xp 00000000 "
                    "08:01 1   /lib/ld.so") ==
          "map:7f000-7f100 r--p 00000000 08:01 1   /lib/ld.so\n"
          "map:7f200-7f300 r-xp 00000000 08:01 1   /lib/ld.so\n");
}

TEST_CASE("Crash: a map line past the line buffer's end is cut, not split",
          "[telemetry][crash][map_lines]") {
    const std::string written = map_lines(std::string(9000, 'y') + "\n");

    // The cut is a tail loss: the resolver reads the address range at the start.
    CHECK(std::count(written.begin(), written.end(), '\n') == 1);
    CHECK(written.rfind("map:", 0) == 0);
    CHECK(written.size() < 4 + 9000 + 1);
}
