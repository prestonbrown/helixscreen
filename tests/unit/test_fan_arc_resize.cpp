// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_fan_arc_resize.h"
#include "ui_progress_arc.h"

#include "lvgl_test_fixture.h"

#include "catch_amalgamated.hpp"

// A card with dial_container and dial_arc children, zero padding and border.
static void make_fan_card(lv_obj_t* parent, int card_w, int card_h, int container_w,
                          int container_h, lv_obj_t** out_card, lv_obj_t** out_container,
                          lv_obj_t** out_arc) {
    *out_card = lv_obj_create(parent);
    lv_obj_set_size(*out_card, card_w, card_h);
    lv_obj_set_style_pad_all(*out_card, 0, 0);
    lv_obj_set_style_border_width(*out_card, 0, 0);

    *out_container = lv_obj_create(*out_card);
    lv_obj_set_name(*out_container, "dial_container");
    lv_obj_set_size(*out_container, container_w, container_h);
    lv_obj_set_style_pad_all(*out_container, 0, 0);
    lv_obj_set_style_border_width(*out_container, 0, 0);

    *out_arc = lv_arc_create(*out_container);
    lv_obj_set_name(*out_arc, "dial_arc");
}

TEST_CASE_METHOD(LVGLTestFixture, "fan_arc_attach_auto_resize: resizes on SIZE_CHANGED",
                 "[fan][arc][resize]") {
    lv_obj_t *card, *container, *arc;
    make_fan_card(test_screen(), 200, 300, 180, 160, &card, &container, &arc);

    lv_obj_update_layout(test_screen());
    helix::ui::fan_arc_attach_auto_resize(card);

    int32_t initial_size = lv_obj_get_width(arc);
    REQUIRE(initial_size > 0);

    // Shrink the container — SIZE_CHANGED on it triggers helper resize
    lv_obj_set_size(card, 120, 200);
    lv_obj_set_size(container, 100, 100);
    lv_obj_update_layout(test_screen());
    process_lvgl(50);

    int32_t new_size = lv_obj_get_width(arc);
    REQUIRE(new_size != initial_size);           // Size should have changed
    REQUIRE(new_size == lv_obj_get_height(arc)); // Still square
}
