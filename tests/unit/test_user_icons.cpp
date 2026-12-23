// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_user_icons.cpp
 * @brief The user icon folder: the name rule, the converter's formats and limits, and
 *        what a scan offers.
 */

#include "../test_helpers/icon_test_images.h"
#include "../test_helpers/unique_temp_dir.h"
#include "stb_alloc_budget.h"
#include "stb_image.h"
#include "user_icons.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix::user_icons;

using helix::test::ScopedTempDir;

TEST_CASE("user icons: a file the converter refuses writes nothing", "[user_icons]") {
    ScopedTempDir dir("user_icons_refuse");
    const auto refused = [&](const std::string& file) {
        const std::string out = dir.file(file + ".bin");
        const Status s = convert(dir.file(file), out);
        CHECK_FALSE(std::filesystem::exists(out));
        return s;
    };

    // Over the size cap: never read, whatever it holds.
    std::string big(kMaxSourceBytes + 1, '\0');
    big.replace(0, 8, "\x89PNG\r\n\x1a\n");
    helix::test::write_bytes(dir.file("big.png"), big.data(), big.size());
    CHECK(refused("big.png") == Status::TooLarge);

    // A side over the cap: refused from the header, before any decode.
    REQUIRE(helix::test::write_square_png(dir.file("tall.png"), 4, kMaxSourceSide + 1));
    CHECK(refused("tall.png") == Status::TooManyPx);
    REQUIRE(helix::test::write_square_png(dir.file("edge.png"), kMaxSourceSide, 4));
    CHECK(convert(dir.file("edge.png"), dir.file("edge.bin")) == Status::Ok);

    // Bytes that are not PNG, JPEG or BMP never reach a decoder, whatever the extension.
    const std::string gif = "GIF89a\x01\x00\x01\x00\x80\x00\x00";
    helix::test::write_bytes(dir.file("anim.png"), gif.data(), gif.size());
    CHECK(refused("anim.png") == Status::NotImage);
    helix::test::write_bytes(dir.file("empty.png"), "", 0);
    CHECK(refused("empty.png") == Status::NotImage);

    // A truncated PNG: its header still announces a valid size, its pixels are gone.
    REQUIRE(helix::test::write_square_png(dir.file("whole.png"), 32, 32));
    std::ifstream in(dir.file("whole.png"), std::ios::binary);
    std::string whole((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    REQUIRE(whole.size() > 60);
    helix::test::write_bytes(dir.file("cut.png"), whole.data(), 60);
    REQUIRE(check_file(dir.file("cut.png")) == Status::Ok);
    CHECK(refused("cut.png") == Status::Undecodable);

    // Nothing to draw.
    std::vector<uint8_t> clear(16 * 16 * 4, 0);
    unsigned char* png = nullptr;
    size_t size = 0;
    REQUIRE(lodepng_encode32(&png, &size, clear.data(), 16, 16) == 0);
    helix::test::write_bytes(dir.file("clear.png"), png, size);
    free(png);
    CHECK(refused("clear.png") == Status::Blank);

    // A link is never followed.
    REQUIRE(::symlink(dir.file("whole.png").c_str(), dir.file("link.png").c_str()) == 0);
    CHECK(refused("link.png") == Status::Missing);
    CHECK(refused("nope.png") == Status::Missing);
}

TEST_CASE("user icons: a scan lists the folder's pictures once each", "[user_icons]") {
    ScopedTempDir dir("user_icons_scan");
    const std::string icons = dir.file("icons");
    const std::string cache = dir.file("cache");
    std::filesystem::create_directories(icons);
    REQUIRE(helix::test::write_square_png(icons + "/flux.png", 16, 16));
    REQUIRE(helix::test::write_square_bmp(icons + "/Flux.bmp", 16, 16)); // same name: png wins
    REQUIRE(helix::test::write_square_jpg(icons + "/Bolt Logo.jpg", 16, 16));
    REQUIRE(helix::test::write_square_png(icons + "/.hidden.png", 16, 16));
    std::filesystem::create_directories(icons + "/folder.png");
    REQUIRE(::symlink((icons + "/flux.png").c_str(), (icons + "/linked.png").c_str()) == 0);
    helix::test::write_bytes(icons + "/notes.txt", "x", 1);

    Store store(icons, cache);
    store.scan();
    CHECK(store.usable_names() == std::vector<std::string>{"bolt_logo", "flux"});
    REQUIRE(store.find("flux"));
    CHECK(store.find("flux")->filename == "flux.png");
    const auto dup = std::find_if(store.icons().begin(), store.icons().end(),
                                  [](const Icon& i) { return i.status == Status::Duplicate; });
    REQUIRE(dup != store.icons().end());
    CHECK(dup->filename == "Flux.bmp");
    CHECK_FALSE(store.find("hidden"));
    CHECK_FALSE(store.find("linked"));
    CHECK_FALSE(store.find("folder"));
}

TEST_CASE("user icons: the cache converts once and follows a replaced file", "[user_icons]") {
    ScopedTempDir dir("user_icons_cache");
    const std::string icons = dir.file("icons");
    const std::string cache = dir.file("cache");
    std::filesystem::create_directories(icons);
    REQUIRE(helix::test::write_square_png(icons + "/flux.png", 16, 16));
    Store store(icons, cache);
    store.scan();

    const std::string first = store.cached_bin("flux");
    REQUIRE_FALSE(first.empty());
    REQUIRE(std::filesystem::exists(first));
    const auto written = std::filesystem::last_write_time(first);
    CHECK(store.cached_bin("flux") == first);
    CHECK(std::filesystem::last_write_time(first) == written); // not converted again

    // A different file under the same name is a new cache entry; the old one goes.
    REQUIRE(helix::test::write_square_png(icons + "/flux.png", 24, 24));
    store.scan();
    const std::string second = store.cached_bin("flux");
    REQUIRE_FALSE(second.empty());
    CHECK(second != first);
    store.scan();
    CHECK_FALSE(std::filesystem::exists(first));
    CHECK(std::filesystem::exists(second));

    // A file that fails stays failed, and offered by no picker, until it changes.
    helix::test::write_bytes(icons + "/bad.png", "\x89PNG\r\n\x1a\n", 8);
    store.scan();
    CHECK(store.cached_bin("bad").empty());
    store.scan();
    REQUIRE(store.find("bad"));
    CHECK(store.find("bad")->status == Status::Undecodable);
    CHECK(store.usable_names() == std::vector<std::string>{"flux"});

    // Gone from the folder: no cache, nothing offered.
    std::filesystem::remove(icons + "/flux.png");
    store.scan();
    CHECK(store.cached_bin("flux").empty());
    CHECK_FALSE(std::filesystem::exists(second));
}

TEST_CASE("user icons: a PNG that inflates past its declared size fails within a budget",
          "[user_icons][stb_budget]") {
    ScopedTempDir dir("user_icons_bomb");
    const std::string bomb = helix::test::png_bomb(512, 512, 48u * 1024 * 1024);
    REQUIRE(bomb.size() <= kMaxSourceBytes);
    helix::test::write_bytes(dir.file("bomb.png"), bomb.data(), bomb.size());
    REQUIRE(check_file(dir.file("bomb.png")) == Status::Ok); // its header is plausible

    helix::StbAllocBudget outer(SIZE_MAX / 2); // sees every stb allocation the decode makes
    CHECK(convert(dir.file("bomb.png"), dir.file("bomb.bin")) == Status::Undecodable);
    CHECK(outer.peak() < 8u * 1024 * 1024);
    CHECK_FALSE(std::filesystem::exists(dir.file("bomb.bin")));

    // A real picture of the largest size still fits.
    REQUIRE(helix::test::write_square_png(dir.file("big.png"), kMaxSourceSide, kMaxSourceSide));
    CHECK(convert(dir.file("big.png"), dir.file("big.bin")) == Status::Ok);
}

TEST_CASE("user icons: the stb budget refuses what would pass its ceiling",
          "[user_icons][stb_budget]") {
    {
        helix::StbAllocBudget budget(1000);
        void* p = helix::stb_budget_malloc(600);
        REQUIRE(p);
        CHECK(helix::stb_budget_malloc(500) == nullptr);
        void* q = helix::stb_budget_realloc(p, 900);
        REQUIRE(q);
        CHECK(helix::stb_budget_realloc(q, 1100) == nullptr);
        helix::stb_budget_free(q);
        void* r = helix::stb_budget_malloc(1000); // freed memory counts no more
        CHECK(r);
        helix::stb_budget_free(r);
        CHECK(budget.peak() == 1000);
    }
    void* free_again = helix::stb_budget_malloc(4096); // no budget: no ceiling
    CHECK(free_again);
    helix::stb_budget_free(free_again);
}

namespace {

/// Decodes @p bytes to RGBA under the budget its header calls for; the peak it held, or
/// 0 when the decode failed.
size_t peak_within_budget(const std::string& bytes, size_t* budget_out) {
    const auto* data = reinterpret_cast<const stbi_uc*>(bytes.data());
    const int len = static_cast<int>(bytes.size());
    int w = 0, h = 0, comp = 0;
    REQUIRE(stbi_info_from_memory(data, len, &w, &h, &comp));
    *budget_out =
        helix::stb_decode_budget(w, h, bytes.size(), stbi_is_16_bit_from_memory(data, len) != 0);
    helix::StbAllocBudget budget(*budget_out);
    stbi_uc* px = stbi_load_from_memory(data, len, &w, &h, &comp, 4);
    if (!px) {
        return 0;
    }
    stbi_image_free(px);
    return budget.peak();
}

} // namespace

TEST_CASE("stb budget: a 16-bit interlaced RGBA PNG at the icon limit decodes within it",
          "[user_icons][stb_budget]") {
    const std::string png =
        helix::test::png_zeros(kMaxSourceSide, kMaxSourceSide, 16, 6, true,
                               helix::test::png_raw_size(kMaxSourceSide, kMaxSourceSide, 8, true));
    REQUIRE(png.size() < kMaxSourceBytes);
    size_t budget = 0;
    const size_t peak = peak_within_budget(png, &budget);
    CHECK(peak > 0); // it decoded
    CHECK(peak <= budget);

    // And as an icon: it decodes (all clear, so nothing to draw) rather than failing.
    ScopedTempDir dir("user_icons_16bit");
    helix::test::write_bytes(dir.file("deep.png"), png.data(), png.size());
    CHECK(convert(dir.file("deep.png"), dir.file("deep.bin")) == Status::Blank);
}
