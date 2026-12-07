// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: exercises patches/lvgl_indev_active_cleared.patch, which has
//                 no HelixScreen header to include

/**
 * @file test_indev_active_cleared.cpp
 * @brief lv_indev_active() names a device only while that device is being read.
 *
 * Callers outside any read take a non-null lv_indev_active() for a live
 * gesture: GridEditMode::enter() marks the gesture inert and reads the point
 * from it. A disabled device's read timer, such as the touch pointer the
 * rotation probe switches off, must not leave it named between reads, and a
 * device freed while named must not stay named (prestonbrown/helixscreen#2177).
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
