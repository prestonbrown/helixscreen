// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// system/log_path_probe.h. An open alone succeeds on a full tmpfs (it takes only an inode), so
// the probe checks free space and writes real bytes. ENOSPC on that write needs a root mount to
// reproduce, so its unlink is not covered here.

#include "../test_helpers/unique_temp_dir.h"
#include "system/log_path_probe.h"

#include <cstdint>
#include <limits>
#include <string>
#include <sys/stat.h>

#include "../catch_amalgamated.hpp"

using helix::system::probe_log_path_writable;
using ScratchDir = helix::test::ScopedTempDir;

TEST_CASE("probe_log_path_writable: happy path", "[log_path_probe]") {
    ScratchDir dir("log_path_probe");
    const std::string log = dir.file("install.log");

    // Modest threshold — /tmp on any reasonable test host has megabytes free.
    auto result = probe_log_path_writable(log, 4096);

    REQUIRE(result.ok);
    REQUIRE(result.error.empty());

    // Probe wrote the sentinel; file exists and is non-empty.
    struct stat st {};
    REQUIRE(::stat(log.c_str(), &st) == 0);
    REQUIRE(st.st_size > 0);
}

TEST_CASE("probe_log_path_writable: rejects insufficient free space", "[log_path_probe]") {
    ScratchDir dir("log_path_probe");
    const std::string log = dir.file("install.log");

    // Demand more bytes than any real filesystem could ever offer.
    constexpr std::uint64_t absurd = std::numeric_limits<std::uint64_t>::max() / 2;
    auto result = probe_log_path_writable(log, absurd);

    REQUIRE_FALSE(result.ok);
    REQUIRE_THAT(result.error, Catch::Matchers::ContainsSubstring("bytes free"));

    // Headroom check fails *before* open() — no stub file should exist.
    struct stat st {};
    REQUIRE(::stat(log.c_str(), &st) != 0);
}

TEST_CASE("probe_log_path_writable: open failure surfaces errno", "[log_path_probe]") {
    // Parent directory does not exist — open(O_CREAT) returns ENOENT.
    const std::string bogus = "/nonexistent_log_path_probe_xyz/install.log";

    auto result = probe_log_path_writable(bogus, 0);

    REQUIRE_FALSE(result.ok);
    REQUIRE_FALSE(result.error.empty());
}
