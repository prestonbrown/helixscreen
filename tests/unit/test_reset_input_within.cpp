// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_reset_input_within.cpp
 * @brief helix::ui::reset_input_within, the input reset a toast's teardown runs.
 *
 * ToastManager::detach_from_input resets through it before the toast's objects
 * are retired. Each case builds a toast's shape (a root with an action button
 * inside it) and calls the helper as the teardown does, with pointer input from
 * real indev reads.
 */

#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_pointer_indev.h"

#include "../catch_amalgamated.hpp"

using helix_test::ScopedPointerIndev;

namespace {

lv_point_t center_of(lv_obj_t* obj) {
    lv_obj_update_layout(obj);
    lv_area_t area;
    lv_obj_get_coords(obj, &area);
    return {(area.x1 + area.x2) / 2, (area.y1 + area.y2) / 2};
}

/// A toast's shape in the bottom-right corner of its parent, clear of the top
/// left where a case holds a press elsewhere.
struct ToastShape {
    lv_obj_t* root = nullptr;
    lv_obj_t* action_btn = nullptr;
};

ToastShape make_toast(lv_obj_t* parent) {
    ToastShape toast;
    toast.root = lv_obj_create(parent);
    lv_obj_set_size(toast.root, 240, 100);
    lv_obj_align(toast.root, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_set_scrollable(toast.root, false);
    toast.action_btn = lv_button_create(toast.root);
    lv_obj_set_size(toast.action_btn, 60, 40);
    lv_obj_align(toast.action_btn, LV_ALIGN_RIGHT_MID, 0, 0);
    lv_obj_update_layout(parent);
    return toast;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a toast's input reset clears a scroll throw still running inside it",
                 "[toast][indev][ui_utils]") {
    ScopedPointerIndev indev;
    const ToastShape toast = make_toast(test_screen());
    lv_obj_t* detail = lv_obj_create(toast.root);
    lv_obj_set_size(detail, 80, 60);
    lv_obj_align(detail, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t* content = lv_obj_create(detail);
    lv_obj_set_size(content, 60, 240);
    lv_obj_update_layout(test_screen());
    REQUIRE(lv_obj_get_scroll_bottom(detail) > 0);

    // A flick up inside the detail. The lift ends the press, and the throw it
    // starts keeps the detail as the pointer's scroll target with no press
    // target left to name the toast.
    const int step = static_cast<int>(indev.indev()->scroll_limit) + 5;
    lv_point_t p = center_of(detail);
    indev.press(p.x, p.y);
    for (int i = 0; i < 3; ++i) {
        p.y -= step;
        indev.move(p.x, p.y);
    }
    indev.release(p.x, p.y);
    REQUIRE(indev.indev()->pointer.act_obj == nullptr);
    REQUIRE(lv_indev_get_scroll_obj(indev.indev()) == detail);

    helix::ui::reset_input_within(toast.root);
    CHECK(lv_indev_get_scroll_obj(indev.indev()) == nullptr);
}
