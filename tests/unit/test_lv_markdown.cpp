// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: renders through the shipped lib/lv_markdown

#include "lv_markdown.h"
#include "lvgl_test_fixture.h"

#include "catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture, "lv_markdown widgets stack in a flex column",
                 "[markdown][layout]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_width(container, 400);
    lv_obj_set_height(container, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container, 0, 0);
    lv_obj_set_style_pad_row(container, 0, 0);

    lv_obj_t* spacer = lv_obj_create(container);
    lv_obj_set_width(spacer, LV_PCT(100));
    lv_obj_set_height(spacer, 50);
    lv_obj_t* md1 = lv_markdown_create(container);
    lv_markdown_set_text(md1, "# First\n\nParagraph one.");
    lv_obj_t* md2 = lv_markdown_create(container);
    lv_markdown_set_text(md2, "## Second\n\n- Item 1\n- Item 2\n\n> A blockquote");
    lv_obj_update_layout(container);

    CHECK(lv_obj_get_y(md1) >= 50);
    CHECK(lv_obj_get_height(md1) > 0);
    CHECK(lv_obj_get_height(md2) > 0);
    CHECK(lv_obj_get_y(md2) >= lv_obj_get_y(md1) + lv_obj_get_height(md1));
}
