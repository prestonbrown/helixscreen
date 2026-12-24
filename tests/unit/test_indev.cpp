// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// TEST_MIRROR_OK: exercises patches/lvgl_indev_active_cleared.patch, which has
//                 no HelixScreen header to include, and
//                 patches/lvgl_indev_delete_cancels_anim.patch
// TEST_MIRROR_OK: exercises patches/lvgl_scroll_throw_time_based.patch, which has
//                 no HelixScreen header to include

#include "../lvgl_test_fixture.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "indev_read_hook.h"
#include "lvgl/src/core/lv_global.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "../catch_amalgamated.hpp"

// One read hook chained onto several pointer devices
//
// PointerFrameHook fronts the touch pointer and the USB mouse with a single
// static callback. Each device keeps the read callback the hook replaced, so one
// device's sample is never produced by the other's driver, and teardown hands
// each device back its own callback (prestonbrown/helixscreen#1275).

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

// lv_indev_active() names a device only while that device is being read.
//
// Callers outside any read take a non-null lv_indev_active() for a live
// gesture: GridEditMode::enter() marks the gesture inert and reads the point
// from it. A disabled device's read timer, such as the touch pointer the
// rotation probe switches off, must not leave it named between reads, and a
// device freed while named must not stay named (prestonbrown/helixscreen#2177).
//
// A deleted device must also leave no animation pointing at it: the scroll-throw
// animation's var is the lv_indev_t, and its callbacks write through that pointer.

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

// Scroll momentum is measured in wall time, not in frames.
//
// The same flick, read and animated at the nominal 33 ms period and at a slow
// device's 300 ms, must glide the same distance and stop at about the same
// time. At the nominal period every step must match LVGL's per-step recurrence
// exactly, so desktop feel does not move.

namespace {

constexpr uint32_t kNominalMs = LV_DEF_REFR_PERIOD;
constexpr uint32_t kSlowMs = 300;
constexpr int kScrollThrow = 25;

/// Finger speed of 1 px/ms.
constexpr int px_per_read(uint32_t period_ms) {
    return static_cast<int>(period_ms);
}

struct Glide {
    int32_t at_600ms = 0; ///< glide distance 600 ms after the release read
    int32_t total = 0;    ///< glide distance once momentum has run out
    int32_t vect_ori = 0; ///< throw vector the release sampled
    bool ended = false;   ///< momentum ran out within the 3300 ms
};

/// A 300 ms upward flick read every @p period_ms, then momentum stepped at the
/// same period for 3300 ms (a common multiple of both cadences).
Glide flick(lv_obj_t* screen, uint32_t period_ms) {
    lv_obj_t* list = lv_obj_create(screen);
    lv_obj_set_pos(list, 0, 0);
    lv_obj_set_size(list, kTestDisplayWidth, kTestDisplayHeight);
    lv_obj_set_style_pad_all(list, 0, 0);
    lv_obj_t* content = lv_obj_create(list);
    lv_obj_set_size(content, kTestDisplayWidth, 5000);
    lv_obj_update_layout(screen);

    helix_test::ScopedPointerIndev pointer;
    lv_indev_set_scroll_throw(pointer.indev(), kScrollThrow);

    int y = 420;
    pointer.press(400, y);
    for (uint32_t t = 0; t < 300; t += period_ms) {
        lv_tick_inc(period_ms);
        y -= px_per_read(period_ms);
        pointer.move(400, y);
    }
    lv_tick_inc(period_ms);
    const int32_t released_at = lv_obj_get_scroll_y(list);
    pointer.release(400, y);

    Glide g;
    g.vect_ori = pointer.indev()->pointer.scroll_throw_vect_ori.y;
    for (uint32_t t = period_ms; t <= 3300; t += period_ms) {
        lv_tick_inc(period_ms);
        lv_anim_refr_now();
        if (t == 600 || (t < 600 && t + period_ms > 600)) {
            g.at_600ms = lv_obj_get_scroll_y(list) - released_at;
        }
    }
    g.total = lv_obj_get_scroll_y(list) - released_at;
    g.ended = pointer.indev()->pointer.scroll_throw_vect.y == 0;

    lv_obj_delete(list);
    return g;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Scroll throw glides the same distance at any frame rate",
                 "[indev][scroll_throw]") {
    const Glide nominal = flick(test_screen(), kNominalMs);
    const Glide slow = flick(test_screen(), kSlowMs);

    INFO("nominal vect " << nominal.vect_ori << " total " << nominal.total << " at 600ms "
                         << nominal.at_600ms);
    INFO("slow    vect " << slow.vect_ori << " total " << slow.total << " at 600ms "
                         << slow.at_600ms);

    REQUIRE(nominal.total > 100);

    SECTION("the sampled throw vector does not grow with the read period") {
        CHECK(std::abs(slow.vect_ori - nominal.vect_ori) <= 2);
    }

    SECTION("the glide covers the same distance") {
        CHECK(std::abs(slow.total - nominal.total) * 10 <= nominal.total);
    }

    SECTION("the glide is over by the same wall time") {
        CHECK(nominal.ended);
        CHECK(slow.ended);
        CHECK(nominal.at_600ms * 100 >= nominal.total * 95);
        CHECK(slow.at_600ms * 100 >= slow.total * 95);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "A touch on a gliding list stops it and presses nothing",
                 "[indev][scroll_throw]") {
    lv_obj_t* list = lv_obj_create(test_screen());
    lv_obj_set_size(list, kTestDisplayWidth, kTestDisplayHeight);
    lv_obj_t* row = lv_button_create(list);
    lv_obj_set_size(row, 700, 5000);
    int clicks = 0;
    const auto button = [&clicks](lv_obj_t* parent, int32_t x) {
        lv_obj_t* b = lv_button_create(parent);
        lv_obj_set_floating(b, true); // stays under the finger while the list moves
        lv_obj_set_pos(b, x, 0);
        lv_obj_set_size(b, 80, 80);
        lv_obj_add_event_cb(
            b, [](lv_event_t* e) { ++*static_cast<int*>(lv_event_get_user_data(e)); },
            LV_EVENT_CLICKED, &clicks);
        return b;
    };
    lv_obj_t* beside = button(test_screen(), 0);
    lv_obj_t* stop = button(list, 200);
    lv_obj_set_first_touch(stop, true);
    lv_obj_update_layout(test_screen());
    helix_test::ScopedPointerIndev pointer;
    std::vector<lv_event_code_t> heard; // by the row, from the touch
    lv_obj_add_event_cb(
        row,
        [](lv_event_t* e) {
            const lv_event_code_t code = lv_event_get_code(e);
            // HOVER_LEAVE only ends the hover an earlier touch left behind.
            if (code < LV_EVENT_HOVER_LEAVE || code == LV_EVENT_FOCUSED) {
                static_cast<std::vector<lv_event_code_t>*>(lv_event_get_user_data(e))
                    ->push_back(code);
            }
        },
        LV_EVENT_ALL, &heard);
    const auto drag = [&pointer](int from, int to) {
        for (int y = from; y > to; y -= 33) {
            lv_tick_inc(kNominalMs);
            pointer.move(400, y);
        }
    };
    const auto flick = [&] {
        pointer.press(400, 420);
        drag(387, 200);
        pointer.release(400, 200);
        REQUIRE(lv_indev_get_scroll_obj(pointer.indev()) == list);
    };
    for (lv_obj_t* b : {beside, stop}) { // both act on the first touch
        flick();
        clicks = 0;
        lv_area_t at;
        lv_obj_get_coords(b, &at);
        pointer.press(at.x1 + 40, at.y1 + 40);
        pointer.release(at.x1 + 40, at.y1 + 40);
        CHECK(clicks == 1);
        CHECK(lv_indev_get_scroll_obj(pointer.indev()) == nullptr);
    }
    flick();
    heard.clear();

    pointer.press(400, 440); // held past a long press, then dragged on and flicked again
    CHECK(lv_indev_get_scroll_obj(pointer.indev()) == nullptr);
    CHECK_FALSE(lv_obj_has_state(row, LV_STATE_PRESSED));
    lv_tick_inc(1000);
    pointer.move(400, 440);
    const int32_t stopped_at = lv_obj_get_scroll_y(list);
    drag(407, 200);
    CHECK(lv_obj_get_scroll_y(list) > stopped_at + 100);
    pointer.release(400, 200);
    CHECK(lv_indev_get_scroll_obj(pointer.indev()) == list);

    pointer.press(400, 240);
    pointer.release(400, 240);
    CHECK(heard.empty());
    pointer.release(400, 260); // a mouse moving on
    CHECK(std::count(heard.begin(), heard.end(), LV_EVENT_HOVER_OVER) == 1);

    pointer.press(400, 240); // the list is still now
    CHECK(lv_obj_has_state(row, LV_STATE_PRESSED));
    pointer.release(400, 240);
    CHECK(std::count(heard.begin(), heard.end(), LV_EVENT_CLICKED) == 1);
}
