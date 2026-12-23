// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_indev_read_hook.cpp
 * @brief One read hook chained onto several pointer devices
 *
 * PointerFrameHook fronts the touch pointer and the USB mouse with a single
 * static callback. Each device keeps the read callback the hook replaced, so one
 * device's sample is never produced by the other's driver, and teardown hands
 * each device back its own callback (prestonbrown/helixscreen#1275).
 */

#include "../lvgl_test_fixture.h"
#include "indev_read_hook.h"

#include <algorithm>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::IndevReadHook;

namespace {

void touch_driver_read(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    data->point = {11, 22};
    data->state = LV_INDEV_STATE_PRESSED;
}

void mouse_driver_read(lv_indev_t* /*indev*/, lv_indev_data_t* data) {
    data->point = {333, 444};
    data->state = LV_INDEV_STATE_PRESSED;
}

/// LVGL stores only a function pointer, so the hook under test is reached
/// through file scope, the way the backend reaches itself through
/// DisplayBackend::active().
IndevReadHook* g_hook = nullptr;
int g_hook_depth = 0;
int g_hook_max_depth = 0;

/// Refuses to recurse, so a hook that became its own original shows up as a
/// depth of 2 instead of a stack overflow.
void hook_read(lv_indev_t* indev, lv_indev_data_t* data) {
    ++g_hook_depth;
    g_hook_max_depth = std::max(g_hook_max_depth, g_hook_depth);
    if (g_hook_depth == 1 && g_hook != nullptr) {
        g_hook->read_original(indev, data);
    }
    --g_hook_depth;
}

class IndevReadHookFixture : public LVGLTestFixture {
  public:
    IndevReadHookFixture() {
        g_hook = &hook;
        g_hook_depth = 0;
        g_hook_max_depth = 0;
    }
    ~IndevReadHookFixture() override {
        for (lv_indev_t* indev : created) {
            lv_indev_delete(indev);
        }
        g_hook = nullptr;
    }

    lv_indev_t* make_pointer(lv_indev_read_cb_t driver_read) {
        lv_indev_t* indev = lv_indev_create();
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, driver_read);
        created.push_back(indev);
        return indev;
    }

    /// One read, through whatever callback the device currently carries.
    static lv_indev_data_t read(lv_indev_t* indev) {
        lv_indev_data_t data{};
        lv_indev_get_read_cb(indev)(indev, &data);
        return data;
    }

    IndevReadHook hook{hook_read};
    std::vector<lv_indev_t*> created;
};

} // namespace

TEST_CASE_METHOD(IndevReadHookFixture,
                 "Hooked pointers read through their own drivers, and get them back",
                 "[display][indev][rotation]") {
    lv_indev_t* touch = make_pointer(touch_driver_read);
    lv_indev_t* mouse = make_pointer(mouse_driver_read);

    // The backend logs an installed hook on this answer.
    CHECK(hook.install(touch));
    CHECK(hook.install(mouse));

    // Both devices really run the hook, or the reads below prove nothing.
    REQUIRE(lv_indev_get_read_cb(touch) == hook_read);
    REQUIRE(lv_indev_get_read_cb(mouse) == hook_read);

    const lv_indev_data_t from_touch = read(touch);
    CHECK(from_touch.point.x == 11);
    CHECK(from_touch.point.y == 22);

    const lv_indev_data_t from_mouse = read(mouse);
    CHECK(from_mouse.point.x == 333);
    CHECK(from_mouse.point.y == 444);

    hook.restore_all();

    CHECK(lv_indev_get_read_cb(touch) == touch_driver_read);
    CHECK(lv_indev_get_read_cb(mouse) == mouse_driver_read);
    // A restored hook forgets the devices, so a stale call through it reads nothing.
    lv_indev_data_t data{};
    CHECK_FALSE(hook.read_original(touch, &data));
    CHECK_FALSE(hook.read_original(mouse, &data));
}
