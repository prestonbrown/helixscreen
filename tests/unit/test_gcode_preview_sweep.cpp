// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_preview_sweep.cpp
 * @brief Startup removal of the preview copies an earlier run left behind.
 */

#include "../test_helpers/unique_temp_dir.h"
#include "gcode_preview_cache.h"
#include "gcode_preview_sweep.h"
#include "helix_fs.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix::gcode;
namespace fs = std::filesystem;

namespace {

void write_bytes(const fs::path& p, size_t n) {
    std::ofstream out(p, std::ios::binary);
    out << std::string(n, 'G');
}

} // namespace

TEST_CASE("Preview sweep: every copy a past run left is set aside and deleted",
          "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path cache = fs::path(root.path()) / "gcode_temp";
    const fs::path unrelated = fs::path(root.path()) / "thumbs";
    fs::create_directories(cache);
    fs::create_directories(unrelated);
    write_bytes(cache / "preview_1.gcode", 20000);
    write_bytes(cache / "preview_2.gcode.part", 300);
    write_bytes(unrelated / "keep.png", 10);
    // A sweep an earlier run did not finish.
    const fs::path older = fs::path(root.path()) / "gcode_temp.stale-1";
    fs::create_directories(older);
    write_bytes(older / "preview_3.gcode", 700);

    const std::string stale = set_aside_stale_previews(cache.string());
    REQUIRE_FALSE(stale.empty());
    CHECK_FALSE(fs::exists(cache));
    CHECK(fs::exists(fs::path(stale) / "preview_1.gcode"));
    REQUIRE(stale_preview_dirs(cache.string()).size() == 2);

    int pauses = 0;
    const auto freed =
        delete_paced(stale_preview_dirs(cache.string()),
                     SweepPace{4096, std::chrono::milliseconds(0)}, [&](std::chrono::milliseconds) {
                         ++pauses;
                         return true;
                     });

    CHECK(freed == 20000 + 300 + 700);
    CHECK(stale_preview_dirs(cache.string()).empty());
    CHECK_FALSE(fs::exists(stale));
    CHECK_FALSE(fs::exists(older));
    CHECK(fs::exists(unrelated / "keep.png"));
    // The 20000-byte copy shrinks in four 4096-byte slices with a pause after
    // each, and every unlink is followed by one: 4 + 3.
    CHECK(pauses == 7);
}

TEST_CASE("Preview sweep: an empty cache stays where it is", "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path cache = fs::path(root.path()) / "gcode_temp";
    fs::create_directories(cache);

    CHECK(set_aside_stale_previews(cache.string()).empty());
    CHECK(fs::is_directory(cache));
    CHECK(stale_preview_dirs(cache.string()).empty());
}

TEST_CASE("Preview sweep: a stop ends it at the next pause, the rest left for next run",
          "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path cache = fs::path(root.path()) / "gcode_temp";
    fs::create_directories(cache);
    write_bytes(cache / "preview_1.gcode", 100);
    write_bytes(cache / "preview_2.gcode", 100);
    const std::string stale = set_aside_stale_previews(cache.string());
    REQUIRE_FALSE(stale.empty());

    delete_paced({stale}, SweepPace{}, [](std::chrono::milliseconds) { return false; });
    CHECK(fs::exists(stale));
    CHECK(stale_preview_dirs(cache.string()).size() == 1);

    // The thread version: a stop during a long pause returns at once.
    StalePreviewSweeper sweeper;
    const auto t0 = std::chrono::steady_clock::now();
    sweeper.start(cache.string(), SweepPace{8, std::chrono::milliseconds(60000)});
    sweeper.stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5));
    CHECK(fs::exists(stale));
}

TEST_CASE("Preview sweep: a symlink in the stale copies is unlinked, its target untouched",
          "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path print_file = fs::path(root.path()) / "gcodes" / "benchy.gcode";
    fs::create_directories(print_file.parent_path());
    write_bytes(print_file, 20000);
    const fs::path stale = fs::path(root.path()) / "gcode_temp.stale-1";
    fs::create_directories(stale);
    fs::create_symlink(print_file, stale / "preview_1.gcode");

    delete_paced({stale.string()}, SweepPace{4096, std::chrono::milliseconds(0)},
                 [](std::chrono::milliseconds) { return true; });

    CHECK_FALSE(fs::exists(stale));
    CHECK(fs::file_size(print_file) == 20000);
}

TEST_CASE("Preview sweep: a cache another instance holds is left alone", "[gcode_preview_sweep]") {
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path cache = fs::path(root.path()) / "gcode_temp";
    fs::create_directories(cache);

    auto first = std::make_unique<StalePreviewSweeper>();
    REQUIRE(first->start(cache.string()));
    // The first instance's live copy, written after its own sweep.
    write_bytes(cache / "preview_live.gcode", 100);

    StalePreviewSweeper second;
    CHECK_FALSE(second.start(cache.string()));
    CHECK(fs::exists(cache / "preview_live.gcode"));
    CHECK(stale_preview_dirs(cache.string()).empty());

    first.reset();
    StalePreviewSweeper third;
    CHECK(third.start(cache.string(), SweepPace{8, std::chrono::milliseconds(60000)}));
    CHECK_FALSE(fs::exists(cache / "preview_live.gcode"));
}

TEST_CASE("Preview sweep: a cache that cannot be set aside still loses its partials",
          "[gcode_preview_sweep]") {
    if (::geteuid() == 0) {
        SKIP("root renames inside a read-only directory");
    }
    helix::test::ScopedTempDir root("preview-sweep");
    const fs::path parent = fs::path(root.path()) / "ro";
    const fs::path cache = parent / "gcode_temp";
    fs::create_directories(cache);
    write_bytes(cache / "preview_1.gcode", 100);
    write_bytes(cache / "preview_2.gcode.part", 100);
    fs::permissions(parent, fs::perms::owner_read | fs::perms::owner_exec);

    const std::string stale = set_aside_stale_previews(cache.string());
    fs::permissions(parent, fs::perms::owner_all);

    CHECK(stale.empty());
    CHECK(fs::exists(cache / "preview_1.gcode"));
    CHECK_FALSE(fs::exists(cache / "preview_2.gcode.part"));
}

TEST_CASE("Download headroom: a copy must leave the headroom free", "[gcode_preview_sweep]") {
    using helix::fs::download_fits;
    using helix::fs::kDownloadHeadroomBytes;
    CHECK(download_fits(1000, std::nullopt));
    CHECK(download_fits(1000, 1000 + kDownloadHeadroomBytes));
    CHECK_FALSE(download_fits(1000, 999 + kDownloadHeadroomBytes));
    CHECK_FALSE(download_fits(0, kDownloadHeadroomBytes - 1));
}
