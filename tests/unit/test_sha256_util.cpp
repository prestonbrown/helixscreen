// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/file_io.h"
#include "system/sha256_util.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <string>
#include <system_error>

#include "../catch_amalgamated.hpp"

TEST_CASE("compute_file_sha256 hashes a file and reports one it cannot read", "[sha256_util]") {
    const std::string path = helix::test::unique_temp_file("test_sha256_util", "bin");
    const std::string contents = "the quick brown fox\n";
    std::error_code ec;

    SECTION("a readable file hashes to what its bytes hash to") {
        REQUIRE(helix::text_io::write_file_atomic(path, contents));
        // Expected independently: the same bytes through the in-memory hash.
        CHECK(helix::compute_file_sha256(path) == helix::sha256_hex(contents));
    }

    SECTION("a file that cannot be opened answers with nothing") {
        CHECK(helix::compute_file_sha256(path) == "");
    }

    SECTION("a file that opens and cannot be read answers with nothing") {
        // fopen() takes a directory; every read of it then fails. The digest
        // of what was read before the failure is not the file's digest.
        std::filesystem::create_directories(path, ec);
        REQUIRE(std::filesystem::is_directory(path));
        CHECK(helix::compute_file_sha256(path) == "");
    }

    std::filesystem::remove_all(path, ec);
}
