// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../lib/tinfl/tinfl_copy.h"
#include "../test_helpers/sample_checks.h"
#include "stb_image.h"
#include "thumbnail_downscale.h"
#include "thumbnail_png_stream.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::DecodedThumbnail;
using helix::PngHeader;
using helix::PngPalette;
using helix::PngRowDecoder;
using helix::ThumbnailDecodeFailure;
using helix::ThumbnailDims;

namespace {

/// The decode driven by miniz's tinfl, the inflater the firmware's ROM ships,
/// with an allocator that counts and can be told to fail.
struct TestInflate {
    using Decompressor = tinfl_copy::tinfl_decompressor;
    static constexpr size_t kWindow = TINFL_LZ_DICT_SIZE;
    static inline int live = 0;
    static inline int fail_after = -1; ///< allocations left before one fails; -1 never

    static void init(Decompressor* d) {
        tinfl_init(d);
    }
    static int step(Decompressor* d, const uint8_t* in, size_t* in_size, uint8_t* window,
                    uint8_t* next, size_t* out_size, bool more_input) {
        return tinfl_copy::tinfl_decompress(
            d, in, in_size, window, next, out_size,
            tinfl_copy::TINFL_FLAG_PARSE_ZLIB_HEADER |
                (more_input ? tinfl_copy::TINFL_FLAG_HAS_MORE_INPUT : 0));
    }
    static void* alloc(size_t size) {
        if (fail_after == 0) {
            return nullptr;
        }
        if (fail_after > 0) {
            --fail_after;
        }
        ++live;
        return std::malloc(size);
    }
    static void free(void* p) {
        if (p) {
            --live;
        }
        std::free(p);
    }
    static inline size_t free_left = SIZE_MAX / 2;
    static size_t free_bytes() {
        return free_left;
    }
};

std::vector<uint8_t> fixture(const char* name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/" : "tests/fixtures/";
    std::ifstream in(dir + name, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::vector<uint8_t> stb_rgba(const std::vector<uint8_t>& png, int& w, int& h) {
    int n = 0;
    uint8_t* px = stbi_load_from_memory(png.data(), static_cast<int>(png.size()), &w, &h, &n, 4);
    REQUIRE(px != nullptr);
    std::vector<uint8_t> out(px, px + static_cast<size_t>(w) * h * 4);
    stbi_image_free(px);
    return out;
}

/// What the streaming decode must produce: the whole image decoded by
/// stb_image, then downscaled in one go.
std::vector<uint8_t> expected(const std::vector<uint8_t>& png, int max_w, int max_h,
                              ThumbnailDims& dims) {
    int w = 0, h = 0;
    const auto rgba = stb_rgba(png, w, h);
    dims = helix::fit_thumbnail(w, h, max_w, max_h);
    std::vector<uint8_t> out(helix::rgb565a8_size(dims));
    helix::downscale_rgba_to_rgb565a8(rgba.data(), w, h, dims, out.data());
    return out;
}

DecodedThumbnail decode(const std::vector<uint8_t>& png, int max_w, int max_h) {
    return helix::decode_png_thumbnail<TestInflate>(png.data(), png.size(), max_w, max_h);
}

/// Rewrites a chunk's CRC after the test edits its bytes.
void fix_crc(std::vector<uint8_t>& png, size_t chunk_at) {
    const uint32_t len = (uint32_t{png[chunk_at]} << 24) | (uint32_t{png[chunk_at + 1]} << 16) |
                         (uint32_t{png[chunk_at + 2]} << 8) | png[chunk_at + 3];
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = chunk_at + 4; i < chunk_at + 8 + len; ++i) {
        c ^= png[i];
        for (int k = 0; k < 8; ++k) {
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        }
    }
    c ^= 0xFFFFFFFFu;
    for (int k = 0; k < 4; ++k) {
        png[chunk_at + 8 + len + static_cast<size_t>(k)] = static_cast<uint8_t>(c >> (24 - 8 * k));
    }
}

constexpr size_t kIhdrAt = 8;

} // namespace

TEST_CASE("the streaming decode matches a whole-image decode and downscale",
          "[thumbnail][png_stream]") {
    TestInflate::live = 0;
    // The 300x300 fixture inflates to 360KB, so the 32KB window wraps many times.
    // The small fixtures cycle their rows through all five PNG filter types and
    // cover palette+tRNS, an RGB colour key and grey+alpha.
    struct Case {
        const char* name;
        int box;
    };
    for (const Case& c :
         {Case{"thumbnail_300_rgba.png", 166}, Case{"thumb_filters_rgba.png", 37},
          Case{"thumb_filters_rgba.png", 16}, Case{"thumb_filters_rgb_key.png", 37},
          Case{"thumb_filters_grey_alpha.png", 20}, Case{"thumb_filters_palette.png", 37}}) {
        CAPTURE(c.name, c.box);
        const auto png = fixture(c.name);
        REQUIRE(!png.empty());
        ThumbnailDims dims;
        const auto want = expected(png, c.box, c.box, dims);
        const DecodedThumbnail got = decode(png, c.box, c.box);
        REQUIRE(got.failure == ThumbnailDecodeFailure::None);
        REQUIRE(got.pixels != nullptr);
        CHECK(got.dims.w == dims.w);
        CHECK(got.dims.h == dims.h);
        CHECK(std::memcmp(got.pixels, want.data(), want.size()) == 0);
        TestInflate::free(got.pixels);
    }
    CHECK(TestInflate::live == 0);
}

TEST_CASE("an unsupported, truncated or corrupt PNG fails cleanly", "[thumbnail][png_stream]") {
    TestInflate::live = 0;
    const auto png = fixture("thumb_filters_rgba.png");
    constexpr size_t idat = 8 + 25; // after the signature and IHDR
    REQUIRE(std::memcmp(png.data() + idat + 4, "IDAT", 4) == 0);
    const auto header = [&](size_t field, uint8_t value) {
        auto edited = png;
        edited[kIhdrAt + 8 + field] = value;
        fix_crc(edited, kIhdrAt);
        return edited;
    };
    // A changed byte with its CRC left stale: only the CRC can tell.
    auto bad_plte = fixture("thumb_filters_palette.png");
    REQUIRE(std::memcmp(bad_plte.data() + idat + 4, "PLTE", 4) == 0);
    bad_plte[idat + 8] ^= 0xFF;
    auto bad_crc = png;
    bad_crc[idat + 8 + 5] ^= 0xFF;
    auto bad_len = png;
    bad_len[idat] = 0x7F; // claims more bytes than the file holds

    struct Row {
        const char* name;
        std::vector<uint8_t> bytes;
        ThumbnailDecodeFailure failure;
    };
    const auto unsupported = ThumbnailDecodeFailure::Unsupported;
    const auto bad = ThumbnailDecodeFailure::BadImage;
    const Row rows[] = {
        {"interlaced", header(12, 1), unsupported},
        {"16-bit", header(8, 16), unsupported},
        {"4-bit", header(8, 4), unsupported},
        {"no such color type", header(9, 5), unsupported},
        {"width of 16M", header(0, 1), unsupported},
        {"stale PLTE CRC", bad_plte, bad},
        {"stale IDAT CRC", bad_crc, bad},
        {"chunk length past the end", bad_len, bad},
        {"empty", {}, bad},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(decode(row.bytes, 37, 37).failure == row.failure);
    }

    // Cut short anywhere after the header, the way a capped fetch ends one.
    for (size_t keep = 33; keep < png.size(); keep += 97) {
        CAPTURE(keep);
        const std::vector<uint8_t> cut(png.begin(), png.begin() + static_cast<long>(keep));
        const DecodedThumbnail got = decode(cut, 37, 37);
        CHECK(got.pixels == nullptr);
        CHECK(got.failure == bad);
    }
    // The same flip with a matching CRC reaches the inflater, which rejects it.
    auto bad_data = bad_crc;
    fix_crc(bad_data, idat);
    CHECK(decode(bad_data, 37, 37).pixels == nullptr);
    CHECK(TestInflate::live == 0);
}

TEST_CASE("an allocation failure at any point fails the decode and frees what it took",
          "[thumbnail][png_stream]") {
    const auto png = fixture("thumb_filters_rgba.png");
    for (int n = 0; n < 3; ++n) { // the image, the inflater state, the window
        CAPTURE(n);
        TestInflate::live = 0;
        TestInflate::fail_after = n;
        const DecodedThumbnail got = decode(png, 37, 37);
        CHECK(got.pixels == nullptr);
        CHECK(got.failure == ThumbnailDecodeFailure::OutOfMemory);
        CHECK(TestInflate::live == 0);
    }
    TestInflate::fail_after = -1;
}

TEST_CASE("mutated PNGs never crash the decoder", "[thumbnail][png_stream]") {
    TestInflate::live = 0;
    const auto base = fixture("thumb_filters_rgba.png");
    std::mt19937 rng(1234);
    for (int i = 0; i < 3000; ++i) {
        auto png = base;
        const int edits = 1 + static_cast<int>(rng() % 8);
        for (int e = 0; e < edits; ++e) {
            png[rng() % png.size()] = static_cast<uint8_t>(rng());
        }
        if (rng() % 3 == 0) {
            png.resize(rng() % png.size());
        }
        // Mostly re-sign the chunks so edits get past the CRC check to the
        // length, palette, filter and inflate paths.
        if (rng() % 4 != 0) {
            for (size_t at = 8; at + 12 <= png.size();) {
                const uint32_t len = (uint32_t{png[at]} << 24) | (uint32_t{png[at + 1]} << 16) |
                                     (uint32_t{png[at + 2]} << 8) | png[at + 3];
                if (len > png.size() - at - 12) {
                    break;
                }
                fix_crc(png, at);
                at += 12 + len;
            }
        }
        const DecodedThumbnail got = decode(png, 37, 37);
        TestInflate::free(got.pixels);
    }
    CHECK(TestInflate::live == 0);
}

TEST_CASE("a decode that would cut into the PSRAM floor is not started",
          "[thumbnail][png_stream][budget]") {
    TestInflate::live = 0;
    const auto png = fixture("thumbnail_300_rgba.png");
    const ThumbnailDims dims = helix::fit_thumbnail(300, 300, 166, 166);
    const size_t need =
        helix::rgb565a8_size(dims) + helix::thumbnail_decode_working_bytes(300, dims);

    TestInflate::free_left = helix::kThumbnailPsramFloor + need - 1;
    const DecodedThumbnail refused = decode(png, 166, 166);
    CHECK(refused.pixels == nullptr);
    CHECK(refused.failure == ThumbnailDecodeFailure::OutOfMemory);
    CHECK(TestInflate::live == 0); // nothing was even allocated

    TestInflate::free_left = helix::kThumbnailPsramFloor + need;
    const DecodedThumbnail ok = decode(png, 166, 166);
    CHECK(ok.failure == ThumbnailDecodeFailure::None);
    TestInflate::free(ok.pixels);
    TestInflate::free_left = SIZE_MAX / 2;

    using helix::card_thumbnail_fits_budget;
    CHECK(card_thumbnail_fits_budget(880 * 1024, 80 * 1024, 960 * 1024));
    CHECK_FALSE(card_thumbnail_fits_budget(880 * 1024, 80 * 1024 + 1, 960 * 1024));
    CHECK_FALSE(card_thumbnail_fits_budget(970 * 1024, 0, 960 * 1024));      // already over
    CHECK_FALSE(helix::thumbnail_decode_fits(100 * 1024, 0, 0, 256 * 1024)); // under the floor
}

TEST_CASE("decoding into a caller's buffer allocates only the working memory",
          "[thumbnail][png_stream][slots]") {
    TestInflate::live = 0;
    const auto png = fixture("thumbnail_300_rgba.png");
    ThumbnailDims dims;
    const auto want = expected(png, 166, 166, dims);
    std::vector<uint8_t> slot(helix::rgb565a8_size({166, 166}), 0xAA);

    const DecodedThumbnail got = helix::decode_png_thumbnail<TestInflate>(
        png.data(), png.size(), 166, 166, slot.data(), slot.size());
    REQUIRE(got.failure == ThumbnailDecodeFailure::None);
    CHECK(got.pixels == slot.data());
    CHECK(std::memcmp(slot.data(), want.data(), want.size()) == 0);
    CHECK(TestInflate::live == 0); // nothing of the decode's is left over

    // The floor counts only the working memory when the image has a home.
    TestInflate::free_left =
        helix::kThumbnailPsramFloor + helix::thumbnail_decode_working_bytes(300, dims);
    CHECK(helix::decode_png_thumbnail<TestInflate>(png.data(), png.size(), 166, 166, slot.data(),
                                                   slot.size())
              .failure == ThumbnailDecodeFailure::None);
    TestInflate::free_left = SIZE_MAX / 2;

    // A buffer smaller than the box's image is refused, not overrun.
    CHECK(helix::decode_png_thumbnail<TestInflate>(png.data(), png.size(), 166, 166, slot.data(),
                                                   slot.size() - 1)
              .failure == ThumbnailDecodeFailure::Unsupported);
    CHECK(TestInflate::live == 0);
}

TEST_CASE("fit_thumbnail keeps aspect inside the box and never upscales",
          "[thumbnail][downscale]") {
    // The print-status thumbnail box at 800x480.
    constexpr int kBoxW = 377;
    constexpr int kBoxH = 260;
    const ThumbnailDims square = helix::fit_thumbnail(300, 300, kBoxW, kBoxH);
    CHECK(square.w == 260);
    CHECK(square.h == 260);
    // 16:9 fills the box's width rather than shrinking to fit a 260 square.
    const ThumbnailDims wide = helix::fit_thumbnail(640, 360, kBoxW, kBoxH);
    CHECK(wide.w == 377);
    CHECK(wide.h == 212);
    const ThumbnailDims very_wide = helix::fit_thumbnail(1000, 500, kBoxW, kBoxH);
    CHECK(very_wide.w == 377);
    CHECK(very_wide.h == 188);
    // Taller than the box's ratio: height binds.
    const ThumbnailDims tall = helix::fit_thumbnail(200, 400, kBoxW, kBoxH);
    CHECK(tall.w == 130);
    CHECK(tall.h == 260);
    // Already inside the box: kept as is.
    const ThumbnailDims small = helix::fit_thumbnail(320, 180, kBoxW, kBoxH);
    CHECK(small.w == 320);
    CHECK(small.h == 180);
    CHECK(helix::fit_thumbnail(1000, 1, kBoxW, kBoxH).h == 1);
    CHECK(helix::fit_thumbnail(0, 300, kBoxW, kBoxH).w == 0);
    CHECK(helix::rgb565a8_size({260, 260}) == 202800);
    CHECK(helix::rgb565a8_size({kBoxW, kBoxH}) == 294060);
}
