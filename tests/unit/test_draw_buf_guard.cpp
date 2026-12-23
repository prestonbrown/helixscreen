// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// safe_draw_buf_destroy() is the one correct way to free an lv_draw_buf_t a parallel draw
// unit may still be reading (#929). The drain cannot be inspected from outside, so a spy
// draw unit counts its wait_for_finish_cb calls.

#include "../lvgl_test_fixture.h"
#include "../wait_finish_spy.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/lvgl.h"

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture, "safe_draw_buf_destroy drains the draw units before freeing",
                 "[gcode][drawbuf][929]") {
    WaitForFinishSpy spy;

    lv_draw_buf_t* buf = lv_draw_buf_create(16, 16, LV_COLOR_FORMAT_ARGB8888, 0);
    REQUIRE(buf != nullptr);
    REQUIRE(spy.waits() == 0);

    helix::safe_draw_buf_destroy(buf, "test_buf");

    // The whole point of the helper: no in-flight draw task can still be reading the
    // buffer by the time lv_draw_buf_destroy() runs. Dropping the
    // lv_draw_wait_for_finish() call leaves this at 0. A draw unit only renders on its
    // own thread when LVGL has an OS, so only then is there anything to drain; a
    // single-threaded build has already finished every task and drains nothing.
#if LV_USE_OS
    CHECK(spy.waits() == 1);
#else
    CHECK(spy.waits() == 0);
#endif

    // And the caller is not left holding the pointer it just handed over.
    CHECK(buf == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "draw_buf_blit_area never claims more than the buffer holds",
                 "[draw_buf_guard][gcode]") {
    lv_draw_buf_t* buf = lv_draw_buf_create(338, 290, LV_COLOR_FORMAT_ARGB8888, 0);
    REQUIRE(buf != nullptr);

    // A widget that outgrew the cached frame gets the frame's size, for the clip to trim.
    const lv_area_t widget = {100, 40, 100 + 342 - 1, 40 + 294 - 1};
    const lv_area_t area = helix::draw_buf_blit_area(*buf, widget);
    CHECK(area.x1 == 100);
    CHECK(area.y1 == 40);
    CHECK(lv_area_get_width(&area) == 338);
    CHECK(lv_area_get_height(&area) == 290);

    helix::safe_draw_buf_destroy(buf, "tstbufC");
}
