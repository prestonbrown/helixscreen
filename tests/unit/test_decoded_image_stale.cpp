// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_decoded_image_stale.cpp
 * @brief A file rewritten under the same path shows its new pixels with the image cache on.
 *
 * LVGL keys a decoded file by its path, so every writer that replaces a displayed file
 * has to forget the old copy.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/thumbnail_processor_test_access.h"
#include "image_cache_env.h"
#include "printer_image_manager.h"
#include "thumbnail_processor.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <image/lv_image_decoder_private.h>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

namespace {

struct GoodTierCache {
    GoodTierCache() {
        helix::apply_image_cache_bytes(helix::image_cache_bytes(helix::kImageCacheGoodTierKb));
    }
    ~GoodTierCache() {
        helix::apply_image_cache_bytes(0);
    }
};

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() /
               ("helix_stale_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

/// A 4x4 24-bit BMP of one color.
void write_bmp(const std::string& path, uint8_t r, uint8_t g, uint8_t b) {
    std::vector<uint8_t> bmp(54 + 4 * 12, 0);
    const uint32_t size = static_cast<uint32_t>(bmp.size());
    bmp[0] = 'B';
    bmp[1] = 'M';
    bmp[2] = size & 0xFF;
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = 4;
    bmp[22] = 4;
    bmp[26] = 1;
    bmp[28] = 24;
    for (size_t i = 54; i < bmp.size(); i += 3) {
        bmp[i] = b;
        bmp[i + 1] = g;
        bmp[i + 2] = r;
    }
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
}

/// A checksum of the pixels LVGL hands back for `lvgl_path`: the cached copy when it has one.
uint64_t decoded_checksum(const std::string& lvgl_path) {
    lv_image_decoder_dsc_t dsc{};
    if (lv_image_decoder_open(&dsc, lvgl_path.c_str(), nullptr) != LV_RESULT_OK || !dsc.decoded) {
        return 0;
    }
    uint64_t sum = 1469598103934665603ull;
    for (uint32_t i = 0; i < dsc.decoded->data_size; ++i) {
        sum = (sum ^ dsc.decoded->data[i]) * 1099511628211ull;
    }
    lv_image_decoder_close(&dsc);
    return sum;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Image cache: re-importing a printer image shows the new pixels",
                 "[image_cache][stale]") {
    GoodTierCache cache;
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.path.string());
    const std::string source = (tmp.path / "stale-printer.bmp").string();

    write_bmp(source, 200, 20, 20);
    REQUIRE(pim.import_image(source).success);
    const std::string shown = "A:" + pim.get_custom_dir() + "stale-printer-300.bin";
    const uint64_t red = decoded_checksum(shown);
    REQUIRE(red != 0);
    REQUIRE(decoded_checksum(shown) == red);

    write_bmp(source, 20, 20, 200);
    REQUIRE(pim.import_image(source).success);
    CHECK(decoded_checksum(shown) != red);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Image cache: a thumbnail rebuilt under the same name shows the new pixels",
                 "[image_cache][stale]") {
    GoodTierCache cache;
    TempDir tmp;
    REQUIRE(fs::exists("assets/images/filament_spool.png"));
    REQUIRE(fs::exists("assets/images/benchy_thumbnail_white.png"));

    helix::ThumbnailProcessor* proc = ThumbnailProcessorTestAccess::make();
    proc->set_cache_dir(tmp.path.string());
    helix::ThumbnailTarget target;
    target.width = 48;
    target.height = 48;

    std::string out;
    auto build = [&](const char* png) {
        out.clear();
        proc->process_file_async(
            png, "stale-thumb.png", target, [&out](const std::string& path) { out = path; },
            [](const std::string&) {});
        proc->wait_for_completion();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE_FALSE(out.empty());
    };

    build("assets/images/filament_spool.png");
    const std::string first_path = out;
    const uint64_t first = decoded_checksum(first_path);
    REQUIRE(first != 0);
    REQUIRE(decoded_checksum(first_path) == first);

    build("assets/images/benchy_thumbnail_white.png");
    CHECK(out == first_path);
    CHECK(decoded_checksum(out) != first);
    ThumbnailProcessorTestAccess::destroy(proc);
}
