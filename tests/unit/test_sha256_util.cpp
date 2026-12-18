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

TEST_CASE("Sha256Hasher hashes data fed in pieces as one block", "[sha256_util]") {
    std::string data;
    for (int i = 0; i < 1000; ++i)
        data += static_cast<char>(i * 37);
    // Pieces of 1, 63, 64 and 65 bytes cross the 64-byte block boundary every way.
    helix::Sha256Hasher hasher;
    size_t pos = 0;
    for (size_t piece : {1u, 63u, 64u, 65u, 7u}) {
        hasher.update(data.data() + pos, piece);
        pos += piece;
    }
    hasher.update(data.data() + pos, data.size() - pos);
    CHECK(hasher.hex_digest() == helix::sha256_hex(data));
    // FIPS 180-2 appendix B.1.
    CHECK(helix::sha256_hex("abc") ==
          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
}
