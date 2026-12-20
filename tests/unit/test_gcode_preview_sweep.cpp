// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_gcode_preview_sweep.cpp
 * @brief Startup removal of the preview copies an earlier run left behind.
 */

#include "../test_helpers/unique_temp_dir.h"
#include "gcode_preview_cache.h"
#include "gcode_preview_sweep.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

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
    // The 20000-byte copy goes in 4096-byte slices, each with its own pause.
    CHECK(pauses >= 4 + 3);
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

TEST_CASE("Preview copy: a download must leave the reserve free", "[gcode_preview_sweep]") {
    CHECK(preview_fits_disk(1000, std::nullopt));
    CHECK(preview_fits_disk(1000, 1000 + kPreviewFreeReserveBytes));
    CHECK_FALSE(preview_fits_disk(1000, 999 + kPreviewFreeReserveBytes));
}
