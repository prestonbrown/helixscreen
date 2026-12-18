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
using helix::test::read_bin;
using helix::test::ScopedTempDir;

namespace {

uint8_t at(const helix::test::BinImage& img, uint32_t x, uint32_t y) {
    return img.data[static_cast<size_t>(y) * img.header.stride + x];
}

} // namespace

TEST_CASE("user icons: a folder file's icon name", "[user_icons]") {
    struct Case {
        const char* file;
        const char* name;
    };
    const Case cases[] = {
        {"flux.png", "flux"},
        {"Flux Capacitor.PNG", "flux_capacitor"},
        {"a-b_c.jpeg", "a-b_c"},
        {"x.JPG", "x"},
        {"logo.bmp", "logo"},
        {"émoji.png", "__moji"}, // each byte of a non-ASCII letter is one '_'
        {"0123456789012345678901234567890123456789.png", "01234567890123456789012345678901"},
        {".hidden.png", ""},
        {"notes.txt", ""},
        {"anim.gif", ""},
        {"noext", ""},
        {"flux.png.part", ""},
    };
    for (const Case& c : cases) {
        CAPTURE(c.file);
        CHECK(name_from_filename(c.file) == c.name);
    }
    CHECK(is_custom_source("custom:flux"));
    CHECK_FALSE(is_custom_source("custom:"));
    CHECK_FALSE(is_custom_source("custom:../etc"));
    CHECK_FALSE(is_custom_source("custom:Flux"));
    CHECK_FALSE(is_custom_source("flux"));
    CHECK(name_of("custom:flux") == "flux");
    CHECK(name_of("home").empty());
    CHECK(icon_source("flux") == "custom:flux");
}

TEST_CASE("user icons: the mask is the alpha, or dark ink on an opaque picture", "[user_icons]") {
    // One transparent pixel makes the whole picture use its alpha, whatever its colors.
    const uint8_t with_alpha[] = {255, 255, 255, 200, 0, 0, 0, 0};
    CHECK(mono_mask(with_alpha, 2, 1) == std::vector<uint8_t>{200, 0});
    // Opaque: white is background, black is ink, mid grey half.
    const uint8_t opaque[] = {255, 255, 255, 255, 0, 0, 0, 255, 128, 128, 128, 255};
    CHECK(mono_mask(opaque, 3, 1) == std::vector<uint8_t>{0, 255, 127});
    // Luminance weights green over red over blue.
    const uint8_t rgb[] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255};
    CHECK(mono_mask(rgb, 3, 1) == std::vector<uint8_t>{179, 105, 226});
}

TEST_CASE("user icons: PNG, JPG and BMP convert to a 128 px A8 mask", "[user_icons]") {
    ScopedTempDir dir("user_icons_convert");
    REQUIRE(helix::test::write_square_png(dir.file("a.png"), 64, 64, true));
    REQUIRE(helix::test::write_square_jpg(dir.file("b.jpg"), 64, 64));
    REQUIRE(helix::test::write_square_bmp(dir.file("c.bmp"), 64, 64));
    for (const char* f : {"a.png", "b.jpg", "c.bmp"}) {
        CAPTURE(f);
        const std::string out = dir.file(std::string(f) + ".bin");
        REQUIRE(convert(dir.file(f), out) == Status::Ok);
        const auto img = read_bin(out);
        CHECK(img.header.magic == LV_IMAGE_HEADER_MAGIC);
        CHECK(img.header.cf == LV_COLOR_FORMAT_A8);
        CHECK(img.header.w == 128);
        CHECK(img.header.h == 128);
        CHECK(img.header.stride == 128);
        REQUIRE(img.data.size() == 128u * 128u);
        CHECK(at(img, 64, 64) > 230); // the square is ink
        CHECK(at(img, 4, 4) < 25);    // the ground is not
    }
    // The long side is 128 and the aspect is kept.
    REQUIRE(helix::test::write_square_png(dir.file("wide.png"), 64, 32, true));
    REQUIRE(convert(dir.file("wide.png"), dir.file("wide.bin")) == Status::Ok);
    const auto wide = read_bin(dir.file("wide.bin"));
    CHECK(wide.header.w == 128);
    CHECK(wide.header.h == 64);
}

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

TEST_CASE("user icons: the folder offers at most kMaxIcons, in name order", "[user_icons]") {
    ScopedTempDir dir("user_icons_limit");
    const std::string icons = dir.file("icons");
    std::filesystem::create_directories(icons);
    REQUIRE(helix::test::write_square_png(icons + "/i000.png", 8, 8));
    for (size_t i = 1; i <= kMaxIcons; ++i) {
        char name[16];
        std::snprintf(name, sizeof(name), "i%03zu.png", i);
        std::filesystem::copy_file(icons + "/i000.png", icons + "/" + name);
    }
    Store store(icons, dir.file("cache"));
    store.scan();
    REQUIRE(store.icons().size() == kMaxIcons + 1);
    CHECK(store.usable_names().size() == kMaxIcons);
    REQUIRE(store.find("i064"));
    CHECK(store.find("i064")->status == Status::OverLimit);
    CHECK(store.find("i063")->status == Status::Ok);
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

TEST_CASE("user icons: a failed conversion is remembered across restarts until the file changes",
          "[user_icons]") {
    ScopedTempDir dir("user_icons_failed");
    const std::string icons = dir.file("icons");
    const std::string cache = dir.file("cache");
    std::filesystem::create_directories(icons);
    const std::string bomb = helix::test::png_bomb(64, 64, 4u * 1024 * 1024);
    helix::test::write_bytes(icons + "/bomb.png", bomb.data(), bomb.size());
    {
        Store first(icons, cache);
        first.scan();
        CHECK(first.cached_bin("bomb").empty());
    }
    Store next(icons, cache); // a restart
    next.scan();
    REQUIRE(next.find("bomb"));
    CHECK(next.find("bomb")->status == Status::Undecodable);
    CHECK(next.usable_names().empty());

    // A conversion that never finished (the process died in it) counts as failed too.
    REQUIRE(helix::test::write_square_png(icons + "/crash.png", 16, 16));
    const std::string key = cache_key(icons + "/crash.png");
    helix::test::write_bytes(failure_file(cache, "crash", key), "undecodable", 11);
    next.scan();
    REQUIRE(next.find("crash"));
    CHECK(next.find("crash")->status == Status::Undecodable);

    // A new file under the name is tried afresh.
    std::filesystem::remove(icons + "/bomb.png");
    REQUIRE(helix::test::write_square_png(icons + "/bomb.png", 16, 16));
    next.scan();
    CHECK_FALSE(next.cached_bin("bomb").empty());
}

TEST_CASE("user icons: a copy that kept size and mtime is still a new file to the cache",
          "[user_icons]") {
    ScopedTempDir dir("user_icons_key");
    REQUIRE(helix::test::write_square_png(dir.file("a.png"), 16, 16));
    std::filesystem::copy_file(dir.file("a.png"), dir.file("b.png"));
    std::filesystem::last_write_time(dir.file("b.png"),
                                     std::filesystem::last_write_time(dir.file("a.png")));
    REQUIRE(std::filesystem::file_size(dir.file("a.png")) ==
            std::filesystem::file_size(dir.file("b.png")));
    CHECK(cache_key(dir.file("a.png")) != cache_key(dir.file("b.png")));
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

std::string fixture_bytes(const char* name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/" : "tests/fixtures/";
    std::ifstream in(dir + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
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

TEST_CASE("stb budget: progressive JPEGs, three components and CMYK, decode within it",
          "[stb_budget][slow]") {
    // 2048 px, the largest printer picture: the per-pixel share of the budget, not its
    // fixed slack, decides at this size. Slow: two full progressive decodes.
    for (const char* name : {"progressive_444_2048.jpg", "progressive_cmyk_2048.jpg"}) {
        CAPTURE(name);
        const std::string jpg = fixture_bytes(name);
        REQUIRE(jpg.size() > 1000);
        size_t budget = 0;
        const size_t peak = peak_within_budget(jpg, &budget);
        CHECK(peak > 0);
        CHECK(peak <= budget);
    }
}

TEST_CASE("user icons: only a failure the same bytes would repeat is remembered", "[user_icons]") {
    ScopedTempDir dir("user_icons_record");
    const std::string cache = dir.file("cache");
    std::filesystem::create_directories(cache);
    REQUIRE(helix::test::write_square_png(dir.file("ok.png"), 16, 16));
    const std::string key = cache_key(dir.file("ok.png"));

    // The cache file cannot be written (a folder sits at its name): a full disk is the
    // same, and frees up.
    std::filesystem::create_directories(cache_file(cache, "ok", key));
    CHECK(convert_once(dir.file("ok.png"), cache, "ok", key) == Status::WriteFailed);
    CHECK_FALSE(std::filesystem::exists(failure_file(cache, "ok", key)));
    std::filesystem::remove(cache_file(cache, "ok", key));
    CHECK(convert_once(dir.file("ok.png"), cache, "ok", key) == Status::Ok);
    CHECK_FALSE(std::filesystem::exists(failure_file(cache, "ok", key)));

    // A missing file is not a verdict on its bytes either.
    CHECK(convert_once(dir.file("gone.png"), cache, "gone", "k") == Status::Missing);
    CHECK_FALSE(std::filesystem::exists(failure_file(cache, "gone", "k")));

    // Bytes that are no picture are.
    helix::test::write_bytes(dir.file("junk.png"), "junk", 4);
    CHECK(convert_once(dir.file("junk.png"), cache, "junk", "k") == Status::NotImage);
    CHECK(std::filesystem::exists(failure_file(cache, "junk", "k")));
}

namespace {

/// One RGBA pixel.
struct Px {
    uint8_t r, g, b, a;
};

/// @p n copies of @p p, then @p m copies of @p q, as a tight RGBA row.
std::vector<uint8_t> pixels(size_t n, Px p, size_t m = 0, Px q = {}) {
    std::vector<uint8_t> out;
    for (size_t i = 0; i < n + m; ++i) {
        const Px& v = i < n ? p : q;
        out.insert(out.end(), {v.r, v.g, v.b, v.a});
    }
    return out;
}

IconStyle classify_row(const std::vector<uint8_t>& rgba) {
    return classify(rgba.data(), static_cast<uint32_t>(rgba.size() / 4), 1);
}

} // namespace

TEST_CASE("user icons: a picture keeps its colors only when its pixels carry chroma",
          "[user_icons]") {
    // A grey photo whose channels wander a little, as a JPEG's do: mono.
    std::vector<uint8_t> grey;
    for (uint8_t v = 0; v < 230; v += 5) {
        const uint8_t wobble = v % 3 == 0 ? 20 : 0;
        grey.insert(grey.end(), {v, static_cast<uint8_t>(v + wobble / 2),
                                 static_cast<uint8_t>(v + wobble), 255});
    }
    CHECK(classify_row(grey) == IconStyle::Mono);
    // A black glyph on white, and on a clear ground: mono.
    CHECK(classify_row(pixels(10, {0, 0, 0, 255}, 30, {255, 255, 255, 255})) == IconStyle::Mono);
    const auto glyph = helix::test::square_rgba(16, 16, true);
    CHECK(classify(glyph.data(), 16, 16) == IconStyle::Mono);
    // A red and green logo on a clear ground, and a single-color blue icon: color.
    const auto logo = helix::test::color_square_rgba(16, 16, 0xFF0000, 0x00FF00);
    CHECK(classify(logo.data(), 16, 16) == IconStyle::Color);
    CHECK(classify_row(pixels(8, {0, 90, 255, 255}, 24, {0, 0, 0, 0})) == IconStyle::Color);
    // A colored logo on an opaque white ground: color.
    CHECK(classify_row(pixels(4, {200, 30, 30, 255}, 60, {255, 255, 255, 255})) ==
          IconStyle::Color);

    // Chroma: the strongest channel 48 above the weakest counts, 47 does not.
    CHECK(classify_row(pixels(4, {100, 100, 148, 255})) == IconStyle::Color);
    CHECK(classify_row(pixels(4, {100, 100, 147, 255})) == IconStyle::Mono);
    // Share: one in 32 counted pixels is enough, a pixel fewer is not.
    CHECK(classify_row(pixels(2, {255, 0, 0, 255}, 62, {0, 0, 0, 255})) == IconStyle::Color);
    CHECK(classify_row(pixels(2, {255, 0, 0, 255}, 63, {0, 0, 0, 255})) == IconStyle::Mono);
    // Barely visible pixels never count, either way.
    CHECK(classify_row(pixels(10, {255, 0, 0, 127}, 10, {0, 0, 0, 255})) == IconStyle::Mono);
    CHECK(classify_row(pixels(1, {255, 0, 0, 255}, 100, {0, 0, 0, 127})) == IconStyle::Color);
    CHECK(classify_row(pixels(10, {0, 0, 0, 0})) == IconStyle::Mono);
}

TEST_CASE("user icons: a color picture converts to a 128 px ARGB8888 bin", "[user_icons]") {
    ScopedTempDir dir("user_icons_color");
    REQUIRE(helix::test::write_color_png(dir.file("logo.png"), 64, 64));
    REQUIRE(helix::test::write_rgba_jpg(
        dir.file("logo.jpg"), helix::test::color_square_rgba(64, 64, 0xFF0000, 0x00FF00), 64, 64));
    for (const char* f : {"logo.png", "logo.jpg"}) {
        CAPTURE(f);
        const std::string out = dir.file(std::string(f) + ".bin");
        REQUIRE(convert(dir.file(f), out) == Status::Ok);
        CHECK(bin_style(out) == IconStyle::Color);
        const auto img = read_bin(out);
        CHECK(img.header.cf == LV_COLOR_FORMAT_ARGB8888);
        CHECK(img.header.w == 128);
        CHECK(img.header.h == 128);
        CHECK(img.header.stride == 128 * 4);
        REQUIRE(img.data.size() == 128u * 128u * 4u);
        // B, G, R, A: the left of the square red, the right green.
        const auto px = [&](uint32_t x, uint32_t y) {
            return &img.data[static_cast<size_t>(y) * img.header.stride + x * 4];
        };
        const uint8_t* red = px(44, 64);
        CHECK(red[2] > 220);
        CHECK(red[1] < 40);
        CHECK(red[0] < 40);
        CHECK(red[3] == 255);
        const uint8_t* green = px(84, 64);
        CHECK(green[1] > 220);
        CHECK(green[2] < 40);
        CHECK(green[3] == 255);
    }
    // The PNG's ground stays clear; the JPEG's is its opaque white.
    const auto png = read_bin(dir.file("logo.png.bin"));
    CHECK(png.data[(4 * 128 + 4) * 4 + 3] == 0);
    const auto jpg = read_bin(dir.file("logo.jpg.bin"));
    CHECK(jpg.data[(4 * 128 + 4) * 4 + 3] == 255);
    CHECK(jpg.data[(4 * 128 + 4) * 4 + 0] > 240);

    // A mono picture still makes an A8 bin, and the header says which is which.
    REQUIRE(helix::test::write_square_png(dir.file("ink.png"), 64, 64, true));
    REQUIRE(convert(dir.file("ink.png"), dir.file("ink.bin")) == Status::Ok);
    CHECK(bin_style(dir.file("ink.bin")) == IconStyle::Mono);
    CHECK_FALSE(bin_style(dir.file("gone.bin")).has_value());
    CHECK_FALSE(bin_style(dir.file("logo.png")).has_value());
}

TEST_CASE("user icons: the store says which cached icons keep their colors", "[user_icons]") {
    ScopedTempDir dir("user_icons_store_style");
    const std::string icons = dir.file("icons");
    std::filesystem::create_directories(icons);
    REQUIRE(helix::test::write_color_png(icons + "/logo.png", 32, 32));
    REQUIRE(helix::test::write_square_png(icons + "/ink.png", 32, 32, true));
    Store store(icons, dir.file("cache"));
    store.scan();
    // Nothing is known before a conversion.
    CHECK_FALSE(store.style("logo").has_value());
    REQUIRE_FALSE(store.cached_bin("logo").empty());
    REQUIRE_FALSE(store.cached_bin("ink").empty());
    CHECK(store.style("logo") == IconStyle::Color);
    CHECK(store.style("ink") == IconStyle::Mono);
    CHECK_FALSE(store.style("nope").has_value());
}
