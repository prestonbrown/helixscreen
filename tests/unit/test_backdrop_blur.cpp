// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_effects.h"

#include "../lvgl_test_fixture.h"
#include "../wait_finish_spy.h"
#include "backdrop_blur.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui::detail;

TEST_CASE("downscale_2x: handles padded source stride", "[backdrop_blur][downscale]") {
    // 2x2 source with stride 16 (padded from tight stride of 8)
    // Tight stride = 2 * 4 = 8, padded stride = 16 (8 bytes of padding per row)
    constexpr int sw = 2, sh = 2;
    constexpr int padded_stride = 16;
    uint8_t src[padded_stride * sh] = {};

    // Row 0: pixel(0,0)=(10,20,30,255), pixel(1,0)=(50,60,70,255), then 8 bytes padding
    src[0] = 10;
    src[1] = 20;
    src[2] = 30;
    src[3] = 255;
    src[4] = 50;
    src[5] = 60;
    src[6] = 70;
    src[7] = 255;
    // Row 1 at offset 16: pixel(0,1)=(90,100,110,255), pixel(1,1)=(130,140,150,255)
    src[16] = 90;
    src[17] = 100;
    src[18] = 110;
    src[19] = 255;
    src[20] = 130;
    src[21] = 140;
    src[22] = 150;
    src[23] = 255;

    uint8_t dst[4] = {};
    downscale_2x_argb8888(src, dst, sw, sh, padded_stride);

    // Average: (10+50+90+130)/4=70, (20+60+100+140)/4=80, (30+70+110+150)/4=90
    REQUIRE(dst[0] == 70);
    REQUIRE(dst[1] == 80);
    REQUIRE(dst[2] == 90);
    REQUIRE(dst[3] == 255);
}

// Circuit Breaker Tests

TEST_CASE("circuit breaker: a failure disables blur, and cleanup keeps it off",
          "[backdrop_blur][circuit_breaker]") {
    reset_circuit_breaker();
    REQUIRE_FALSE(is_blur_disabled());
    CHECK(helix::ui::create_blurred_backdrop(nullptr, 180) == nullptr);
    CHECK(is_blur_disabled());
    CHECK(helix::ui::create_blurred_backdrop(nullptr, 180) == nullptr);
    helix::ui::backdrop_blur_cleanup();
    CHECK(is_blur_disabled());
    reset_circuit_breaker();
}

// Teardown drain (#1673)

TEST_CASE_METHOD(LVGLTestFixture, "backdrop image delete drains the draw units before freeing",
                 "[backdrop_blur][drawbuf][1673]") {
    // The blurred backdrop is a live image source until the modal
    // teardown deletes its widget. The free must go through
    // helix::safe_draw_buf_destroy() so no in-flight blend on the render
    // thread reads the buffer after it is gone - the same failure shape as
    // the K1 crash, where a blend source was munmap'd mid-draw.
    reset_circuit_breaker();

    lv_obj_t* parent = lv_obj_create(lv_screen_active());
    lv_obj_t* img = helix::ui::create_blurred_backdrop(parent, 180);
    REQUIRE(img != nullptr);

    WaitForFinishSpy spy;
    lv_obj_delete(img);

    CHECK(spy.waits() >= 1);
}

// Modal backdrop by display depth

TEST_CASE("a 16-bit build dims whatever format its framebuffer runs",
          "[backdrop_blur][modal][backdrop]") {
    using helix::ui::backdrop_uses_dim_layer;
    // CC1, AD5M, K1 and Creator 5: built 16-bit, scanned out from a 32bpp framebuffer.
    CHECK(backdrop_uses_dim_layer(16, LV_COLOR_FORMAT_ARGB8888));
    CHECK(backdrop_uses_dim_layer(16, LV_COLOR_FORMAT_RGB565));
    // A 32-bit build on a display that renders RGB565.
    CHECK(backdrop_uses_dim_layer(32, LV_COLOR_FORMAT_RGB565));
    CHECK_FALSE(backdrop_uses_dim_layer(32, LV_COLOR_FORMAT_ARGB8888));
    CHECK_FALSE(backdrop_uses_dim_layer(32, LV_COLOR_FORMAT_XRGB8888));
}

TEST_CASE_METHOD(LVGLTestFixture, "a modal backdrop is a live dim layer on 16 bits, blurred on 32",
                 "[backdrop_blur][modal][backdrop]") {
    reset_circuit_breaker();

    SECTION("16-bit: a translucent layer over the live screen, no picture") {
        lv_display_t* prev = lv_display_get_default();
        alignas(64) static uint8_t draw_buf[64 * 32 * 2];
        lv_display_t* disp = lv_display_create(64, 32);
        lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565);
        lv_display_set_buffers(disp, draw_buf, nullptr, sizeof(draw_buf),
                               LV_DISPLAY_RENDER_MODE_PARTIAL);
        lv_display_set_flush_cb(
            disp, [](lv_display_t* d, const lv_area_t*, uint8_t*) { lv_display_flush_ready(d); });
        lv_display_set_default(disp);

        lv_obj_t* backdrop =
            helix::ui::create_fullscreen_backdrop(lv_display_get_screen_active(disp), 120);
        REQUIRE(backdrop != nullptr);
        // A picture freezes the temperatures and position behind the dialog.
        CHECK_FALSE(lv_obj_check_type(backdrop, &lv_image_class));
        CHECK(lv_obj_get_style_bg_opa(backdrop, LV_PART_MAIN) == 120);
        CHECK_FALSE(helix::ui::retake_backdrop(backdrop, 120));
        // A 16-bit screen is not a failure: the next 32-bit modal still blurs.
        CHECK_FALSE(is_blur_disabled());

        lv_obj_delete(backdrop);
        lv_display_set_default(prev);
        lv_display_delete(disp);
    }

    SECTION("32-bit: the blurred picture") {
        lv_obj_t* backdrop = helix::ui::create_fullscreen_backdrop(lv_screen_active(), 120);
        REQUIRE(backdrop != nullptr);
        CHECK(lv_obj_check_type(backdrop, &lv_image_class));
        lv_obj_delete(backdrop);
    }
}
