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
