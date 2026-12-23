// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: exercises LVGL's lodepng port (lodepng_inspect's bit-depth check) — shipped LVGL
// code with no HelixScreen header
// LVGL's lodepng port decodes into a 4*w*h draw buffer but writes at the source PNG's
// bits per pixel, so a 16-bit PNG (a print thumbnail can be one) would overflow the heap. The port
// refuses depths above 8 before it allocates. Its output is an lv_draw_buf_t, so these check the
// error code, not pixels.

#include "../lvgl_test_fixture.h"

#include <cstdint>
#include <cstdlib>
#include <vector>

// Only the C API is wanted here. The C++ wrapper declares a free
// lodepng::decode() whose overloads clash with another decode() already in
// this translation unit's include graph.
#define LODEPNG_NO_COMPILE_CPP
#include "libs/lodepng/lodepng.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

namespace {

/// Encode a solid-colour image at an arbitrary colour type / bit depth.
/// Returns the PNG bytes, or an empty vector if encoding failed.
std::vector<uint8_t> encode_png(unsigned w, unsigned h, LodePNGColorType colortype,
                                unsigned bitdepth) {
    // Bytes per pixel in the *raw* buffer lodepng_encode_memory() expects.
    unsigned channels = (colortype == LCT_RGBA) ? 4u : 3u;
    size_t raw_bytes = static_cast<size_t>(w) * h * channels * (bitdepth / 8u);

    // A recognisable non-uniform pattern; the exact values do not matter,
    // only that the encoder emits the requested colour mode.
    std::vector<uint8_t> raw(raw_bytes);
    for (size_t i = 0; i < raw.size(); ++i) {
        raw[i] = static_cast<uint8_t>(i * 7u);
    }

    unsigned char* png = nullptr;
    size_t png_size = 0;
    unsigned err = lodepng_encode_memory(&png, &png_size, raw.data(), w, h, colortype, bitdepth);

    std::vector<uint8_t> out;
    if (err == 0 && png != nullptr) {
        out.assign(png, png + png_size);
    }
    free(png);
    return out;
}

/// Decode through the same entry point lv_lodepng.c uses and return the
/// lodepng error code. Frees whatever the decoder handed back.
unsigned decode_error(const std::vector<uint8_t>& png) {
    unsigned char* out = nullptr;
    unsigned w = 0;
    unsigned h = 0;
    unsigned err = lodepng_decode32(&out, &w, &h, png.data(), png.size());
    if (out != nullptr) {
        lv_draw_buf_destroy(reinterpret_cast<lv_draw_buf_t*>(out));
    }
    return err;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "lodepng reads 8-bit PNGs and refuses 16-bit ones",
                 "[lodepng][security]") {
    struct Row {
        const char* name;
        LodePNGColorType type;
        unsigned bitdepth;
        bool decodes;
    };
    const Row rows[] = {
        {"16-bit RGBA, 8 bytes a pixel", LCT_RGBA, 16, false},
        {"16-bit RGB, 6 bytes a pixel", LCT_RGB, 16, false},
        {"8-bit RGBA, as slicers emit", LCT_RGBA, 8, true},
        {"8-bit RGB, as slicers emit", LCT_RGB, 8, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        const std::vector<uint8_t> png = encode_png(8, 8, row.type, row.bitdepth);
        REQUIRE_FALSE(png.empty());
        CHECK((decode_error(png) == 0) == row.decodes);
    }
}

// TEST_MIRROR_OK: exercises patches/lvgl_lodepng_variable_sniff_guard.patch, shipped LVGL code
// with no HelixScreen header
// LVGL asks lodepng about every variable image source, and lodepng reads a size from any buffer
// that starts with the PNG signature. A canvas probes its buffer before clearing it, so a draw
// buffer must be told apart by its color format (prestonbrown/helixscreen#1673).

namespace {

constexpr uint8_t kPngSignature[8] = {0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};

/// A 200x200 I1 buffer, the size InfoQrModal asks for, carrying the stale
/// bytes the K2 crash recorded instead of a cleared palette.
lv_draw_buf_t* buffer_with_stale_png_bytes() {
    lv_draw_buf_t* buf = lv_draw_buf_create(200, 200, LV_COLOR_FORMAT_I1, LV_STRIDE_AUTO);
    REQUIRE(buf != nullptr);
    std::memcpy(buf->data, kPngSignature, sizeof(kPngSignature));
    std::memcpy(buf->data + 16, kPngSignature, sizeof(kPngSignature));
    return buf;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A canvas given an uncleared buffer sizes to the buffer",
                 "[lodepng][image]") {
    lv_draw_buf_t* buf = buffer_with_stale_png_bytes();

    lv_image_header_t header;
    REQUIRE(lv_image_decoder_get_info(buf, &header) == LV_RESULT_OK);
    CHECK(header.w == 200);
    CHECK(header.h == 200);
    CHECK(header.cf == LV_COLOR_FORMAT_I1);

    lv_obj_t* canvas = lv_canvas_create(lv_screen_active());
    lv_canvas_set_draw_buf(canvas, buf);
    lv_obj_update_layout(canvas);
    CHECK(lv_obj_get_width(canvas) == 200);
    CHECK(lv_obj_get_height(canvas) == 200);

    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}

TEST_CASE_METHOD(LVGLTestFixture, "An encoded PNG in memory still decodes by its IHDR",
                 "[lodepng][image]") {
    std::vector<uint8_t> raw(12 * 7 * 4, 0x80);
    unsigned char* png = nullptr;
    size_t png_size = 0;
    REQUIRE(lodepng_encode_memory(&png, &png_size, raw.data(), 12, 7, LCT_RGBA, 8) == 0);

    struct Row {
        const char* name;
        bool raw_alpha_header;
    };
    for (const Row& row : {Row{"declared RAW_ALPHA, as LVGL's image converter emits", true},
                           Row{"header left zeroed", false}}) {
        INFO(row.name);
        lv_image_dsc_t dsc{};
        if (row.raw_alpha_header) {
            dsc.header.magic = LV_IMAGE_HEADER_MAGIC;
            dsc.header.cf = LV_COLOR_FORMAT_RAW_ALPHA;
        }
        dsc.data_size = static_cast<uint32_t>(png_size);
        dsc.data = png;

        lv_image_header_t header;
        REQUIRE(lv_image_decoder_get_info(&dsc, &header) == LV_RESULT_OK);
        CHECK(header.w == 12);
        CHECK(header.h == 7);
    }
    free(png);
}
