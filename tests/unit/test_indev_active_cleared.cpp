// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: exercises patches/lvgl_indev_active_cleared.patch, which has
//                 no HelixScreen header to include, and
//                 patches/lvgl_indev_delete_cancels_anim.patch

/**
 * @file test_indev_active_cleared.cpp
 * @brief lv_indev_active() names a device only while that device is being read.
 *
 * Callers outside any read take a non-null lv_indev_active() for a live
 * gesture: GridEditMode::enter() marks the gesture inert and reads the point
 * from it. A disabled device's read timer, such as the touch pointer the
 * rotation probe switches off, must not leave it named between reads, and a
 * device freed while named must not stay named (prestonbrown/helixscreen#2177).
 *
 * A deleted device must also leave no animation pointing at it: the scroll-throw
 * animation's var is the lv_indev_t, and its callbacks write through that pointer.
 */

#include "../lvgl_test_fixture.h"
#include "lvgl/src/core/lv_global.h"

#include "../catch_amalgamated.hpp"

namespace {

void released_read_cb(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    data->state = LV_INDEV_STATE_RELEASED;
}

lv_indev_t* make_pointer() {
    lv_indev_t* indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, released_read_cb);
    return indev;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "a read of a disabled input device leaves no device active",
                 "[indev][lifetime][2177]") {
    lv_indev_t* indev = make_pointer();
    REQUIRE(lv_indev_active() == nullptr);

    lv_indev_enable(indev, false);
    lv_indev_read(indev);

    CHECK(lv_indev_active() == nullptr);

    lv_indev_delete(indev);
}

TEST_CASE_METHOD(LVGLTestFixture, "deleting the active input device leaves none active",
                 "[indev][lifetime][2177]") {
    lv_indev_t* indev = make_pointer();
    lv_indev_t* bystander = make_pointer();
    lv_obj_t* target = lv_obj_create(test_screen());

    // Only a read in progress names a device, and a device deleted from
    // inside its own read is not something a test can finish safely, so the
    // globals are set to what that read would hold.
    LV_GLOBAL_DEFAULT()->indev_active = indev;
    LV_GLOBAL_DEFAULT()->indev_obj_active = target;

    // Another device's delete leaves the active one named.
    lv_indev_delete(bystander);
    CHECK(lv_indev_active() == indev);
    CHECK(lv_indev_get_active_obj() == target);

    lv_indev_delete(indev);

    CHECK(lv_indev_active() == nullptr);
    CHECK(lv_indev_get_active_obj() == nullptr);

    // Never left dangling into the next case, whatever the checks found.
    LV_GLOBAL_DEFAULT()->indev_active = nullptr;
    LV_GLOBAL_DEFAULT()->indev_obj_active = nullptr;
}

namespace {

/// State the synthetic indev's read callback reports. File-scope because LVGL
/// retains the callback for as long as the indev lives.
struct ThrowIndevState {
    lv_point_t point{0, 0};
    lv_indev_state_t state{LV_INDEV_STATE_RELEASED};
};

ThrowIndevState g_throw_indev_state;

void throw_indev_read_cb(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    data->point = g_throw_indev_state.point;
    data->state = g_throw_indev_state.state;
}

/// Virtual-clock step between synthetic reads, fine enough that the drag below
/// registers as motion rather than one teleport.
constexpr int kReadStepMs = 10;

void send(lv_indev_t* indev, int x, int y, lv_indev_state_t state) {
    g_throw_indev_state.point = {x, y};
    g_throw_indev_state.state = state;
    lv_tick_inc(kReadStepMs);
    lv_indev_read(indev);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "lv_indev_delete leaves no animation targeting the device",
                 "[indev][lifetime][anim]") {
    // A container whose content is taller than itself, so a vertical drag
    // inside it actually scrolls and sets indev->pointer.scroll_obj — the one
    // condition indev_proc_release() checks before starting the throw.
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_pos(container, 0, 0);
    lv_obj_set_size(container, 200, 200);
    lv_obj_set_style_pad_all(container, 0, 0);
    lv_obj_set_scrollable(container, true);

    lv_obj_t* tall = lv_obj_create(container);
    lv_obj_set_size(tall, 180, 1000);
    lv_obj_update_layout(test_screen());

    lv_indev_t* indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, throw_indev_read_cb);

    // Flick upward inside the container. The steps clear LVGL's scroll limit
    // (LV_INDEV_DEF_SCROLL_LIMIT, 10px) several times over, and the last one
    // still carries motion when the finger lifts, which is what leaves
    // momentum behind.
    send(indev, 100, 180, LV_INDEV_STATE_PRESSED);
    for (int y = 160; y >= 40; y -= 20) {
        send(indev, 100, y, LV_INDEV_STATE_PRESSED);
    }
    send(indev, 100, 40, LV_INDEV_STATE_RELEASED);

    // Precondition, not the assertion under test: without a live throw
    // animation there is nothing for the delete to clean up and the check
    // below would pass having proven nothing.
    REQUIRE(lv_anim_get(indev, nullptr) != nullptr);

    // Kept only as a search key for lv_anim_get(), which compares var and
    // never dereferences it.
    void* const deleted_indev = indev;
    lv_indev_delete(indev);

    CHECK(lv_anim_get(deleted_indev, nullptr) == nullptr);
}
