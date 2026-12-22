// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_thumbnail_cache.cpp
 * @brief ThumbnailCache paths, disk pressure, stale and invalidated files, and save_raw_png
 */

#include "../../include/thumbnail_cache.h"
#include "app_globals.h"
#include "test_helpers/unique_temp_dir.h"

#include <filesystem>
#include <fstream>

#include "../catch_amalgamated.hpp"

TEST_CASE("ThumbnailCache LVGL path helpers", "[assets][cache]") {
    struct Row {
        const char* path;
        bool lvgl;
        const char* as_lvgl;
    };
    const Row rows[] = {
        {"A:/path/to/file.png", true, "A:/path/to/file.png"},
        {"A:relative/path.bin", true, "A:relative/path.bin"},
        {"/path/to/file.png", false, "A:/path/to/file.png"},
        {"relative/path.png", false, "A:relative/path.png"},
        {"B:/wrong/prefix.png", false, "A:B:/wrong/prefix.png"},
        {"A", false, "A:A"},
        {"", false, nullptr},
    };
    for (const auto& row : rows) {
        INFO(row.path);
        CHECK(ThumbnailCache::is_lvgl_path(row.path) == row.lvgl);
        if (row.as_lvgl) {
            CHECK(ThumbnailCache::to_lvgl_path(row.path) == row.as_lvgl);
        }
    }
}

TEST_CASE("ThumbnailCache: unknown free space is not disk pressure", "[assets][cache]") {
    using P = ThumbnailCache::DiskPressure;
    constexpr size_t critical = 10, low = 50;
    CHECK(ThumbnailCache::classify_disk_pressure(std::nullopt, critical, low) == P::Normal);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{0}, critical, low) == P::Critical);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{9}, critical, low) == P::Critical);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{10}, critical, low) == P::Low);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{49}, critical, low) == P::Low);
    CHECK(ThumbnailCache::classify_disk_pressure(size_t{50}, critical, low) == P::Normal);
}

TEST_CASE("ThumbnailCache: a newer source or invalidate removes the cached PNG",
          "[assets][cache][invalidation]") {
    ThumbnailCache& cache = get_thumbnail_cache();
    const std::string source = "test_age_validation_" + helix::test::unique_suffix() + ".png";
    const std::string cache_path = cache.get_cache_path(source);
    const auto write = [](const std::string& path) {
        std::ofstream ofs(path, std::ios::binary);
        REQUIRE(ofs.good());
        ofs << "\x89PNG\r\n\x1a\n";
    };
    write(cache_path);

    // No source time, or an older source: the cached file stands.
    CHECK(ThumbnailCache::is_lvgl_path(cache.get_if_cached(source)));
    CHECK_FALSE(cache.get_if_cached(source, 0).empty());
    CHECK_FALSE(cache.get_if_cached(source, std::time(nullptr) - 3600).empty());
    // A newer source makes it stale, and it goes.
    CHECK(cache.get_if_cached(source, std::time(nullptr) + 3600).empty());
    CHECK_FALSE(std::filesystem::exists(cache_path));

    // invalidate() takes the scaled variants with the PNG.
    const std::string stem =
        cache.get_cache_dir() + "/" + std::filesystem::path(cache_path).stem().string();
    const std::string files[] = {cache_path, stem + "_120x120_RGB565.bin",
                                 stem + "_160x160_RGB565.bin"};
    for (const auto& file : files) {
        write(file);
    }
    CHECK(cache.invalidate(source) >= 1);
    for (const auto& file : files) {
        CAPTURE(file);
        CHECK_FALSE(std::filesystem::exists(file));
    }
}

TEST_CASE("ThumbnailCache save_raw_png stores, finds and invalidates a PNG",
          "[assets][cache][save_raw_png]") {
    ThumbnailCache& cache = get_thumbnail_cache();
    // A real 1x1 PNG.
    const std::vector<uint8_t> valid_png = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48,
        0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x02, 0x00, 0x00,
        0x00, 0x90, 0x77, 0x53, 0xDE, 0x00, 0x00, 0x00, 0x0C, 0x49, 0x44, 0x41, 0x54, 0x08,
        0xD7, 0x63, 0xF8, 0xFF, 0xFF, 0x3F, 0x00, 0x05, 0xFE, 0x02, 0xFE, 0xA3, 0x56, 0x4A,
        0x25, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};

    const std::string id1 = "test_save_raw_1_" + helix::test::unique_suffix();
    const std::string id2 = "test_save_raw_2_" + helix::test::unique_suffix();
    const std::string path1 = cache.save_raw_png(helix::ThumbnailSource::Moonraker, id1, valid_png);
    const std::string path2 = cache.save_raw_png(helix::ThumbnailSource::Moonraker, id2, valid_png);
    REQUIRE(ThumbnailCache::is_lvgl_path(path1));
    REQUIRE(ThumbnailCache::is_lvgl_path(path2));
    REQUIRE(path1 != path2);

    std::ifstream ifs(path1.substr(2), std::ios::binary);
    const std::vector<uint8_t> read_back((std::istreambuf_iterator<char>(ifs)),
                                         std::istreambuf_iterator<char>());
    CHECK(read_back == valid_png);
    CHECK(cache.get_if_cached(id1) == path1);

    CHECK(cache.invalidate(id1) >= 1);
    CHECK_FALSE(std::filesystem::exists(path1.substr(2)));
    CHECK(std::filesystem::exists(path2.substr(2)));
    cache.invalidate(id2);
}

TEST_CASE("ThumbnailCache save_raw_png rejects what is not a picture",
          "[assets][cache][save_raw_png]") {
    ThumbnailCache& cache = get_thumbnail_cache();
    struct Row {
        const char* name;
        const char* source;
        std::vector<uint8_t> bytes;
    };
    const Row rows[] = {
        {"empty", "test_empty", {}},
        {"shorter than the signature", "test_small", {0x89, 'P', 'N', 'G'}},
        {"wrong magic", "test_invalid_magic", {0, 0, 0, 0, 0, 0, 0, 0}},
        {"JPEG that does not decode",
         "test_jpeg",
         {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46}},
        {"no source identifier", "", {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CHECK(cache.save_raw_png(helix::ThumbnailSource::Moonraker, row.source, row.bytes).empty());
    }
}
