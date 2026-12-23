// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: exercises patches/lvgl_lodepng_variable_sniff_guard.patch, shipped LVGL code
// with no HelixScreen header
// LVGL asks lodepng about every variable image source, and lodepng reads a size from any buffer
// that starts with the PNG signature. A canvas probes its buffer before clearing it, so a draw
// buffer must be told apart by its color format (prestonbrown/helixscreen#1673).

#include "../lvgl_test_fixture.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#define LODEPNG_NO_COMPILE_CPP
#include "libs/lodepng/lodepng.h"

#include "../catch_amalgamated.hpp"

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
