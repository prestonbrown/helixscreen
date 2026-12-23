// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_rotation_probe_tap_detection.cpp
 * @brief Tests for the two defects that made the first-boot rotation probe
 *        register zero taps on a working touchscreen (K1C)
 *
 * 1. The probe's poll loop calls lv_timer_handler() every iteration. The
 *    debounced resize fanout runs the theme layout refresh from there, which
 *    measured 2.9s of every 5s window on that device - the loop took no touch
 *    sample for most of the window a user was reacting in. DisplayManager now
 *    suspends the fanout for the duration of the probe.
 *
 * 2. LVGL's evdev read drains the whole fd per call and reports only the final
 *    state, so a press and its release arriving between two polls collapse into
 *    one RELEASED sample. Level-testing `state == PRESSED` drops that tap
 *    silently. helix::TapLatch latches the edge instead.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/display_manager_test_access.h"
#include "display_manager.h"

#include "../catch_amalgamated.hpp"

// Helpers

namespace {

// ResizeCallback is a plain function pointer, so the observed count has to be
// file scope. Reset it at the start of every test that uses it.
int g_resize_calls = 0;

void count_resize() {
    g_resize_calls++;
}

/// Timers whose user data points anywhere inside @p owner, members included.
int timers_pointing_into(const DisplayManager& owner) {
    const auto* lo = reinterpret_cast<const char*>(&owner);
    const auto* hi = lo + sizeof(DisplayManager);
    int n = 0;
    for (lv_timer_t* t = lv_timer_get_next(nullptr); t != nullptr; t = lv_timer_get_next(t)) {
        const auto* ud = static_cast<const char*>(lv_timer_get_user_data(t));
        n += (ud >= lo && ud < hi) ? 1 : 0;
    }
    return n;
}

/// Event callbacks on @p obj whose user data is @p owner.
int event_cbs_pointing_at(lv_obj_t* obj, const void* owner) {
    int n = 0;
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); i++) {
        n += lv_event_dsc_get_user_data(lv_obj_get_event_dsc(obj, i)) == owner ? 1 : 0;
    }
    return n;
}

// Callbacks for the register-during-fan-out test. ResizeCallback is a plain
// function pointer, so each distinct callback needs its own function.
DisplayManager* g_registering_mgr = nullptr;
int g_registering_calls = 0;
int g_late_calls = 0;

void cb_a() {
    g_resize_calls++;
}
void cb_b() {
    g_resize_calls++;
}
void cb_c() {
    g_resize_calls++;
}
void late_1() {
    g_late_calls++;
}
void late_2() {
    g_late_calls++;
}
void late_3() {
    g_late_calls++;
}
void late_4() {
    g_late_calls++;
}
void late_5() {
    g_late_calls++;
}
void late_6() {
    g_late_calls++;
}
void late_7() {
    g_late_calls++;
}
void late_8() {
    g_late_calls++;
}

void register_late_callbacks() {
    g_registering_calls++;
    for (auto cb : {late_1, late_2, late_3, late_4, late_5, late_6, late_7, late_8}) {
        g_registering_mgr->register_resize_callback(cb);
    }
}

} // namespace

/**
 * @brief A settled object with the resize handler installed on it
 *
 * The object's own layout is flushed before the handler is attached, so the
 * only LV_EVENT_SIZE_CHANGED the test observes are the ones it sends.
 */
class ResizeFixture : public LVGLTestFixture {
  protected:
    lv_obj_t* attach_resize_handler(DisplayManager& mgr) {
        lv_obj_t* obj = lv_obj_create(test_screen());
        lv_obj_set_size(obj, 200, 100);
        process_lvgl(300); // flush layout so no spontaneous SIZE_CHANGED follows
        mgr.init_resize_handler(obj);
        mgr.register_resize_callback(count_resize);
        g_resize_calls = 0;
        return obj;
    }
};

// Resize fanout suspension - the probe's poll loop must not block

// The probe can start with a resize already pending from startup, and cycles four
// rotations: none may run the theme refresh inside its poll loop.
TEST_CASE_METHOD(ResizeFixture, "Suspended resize fanout drops pending and new resizes",
                 "[display][rotation_probe][resize]") {
    DisplayManager mgr;
    lv_obj_t* screen = attach_resize_handler(mgr);

    lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
    process_lvgl(50); // timer armed, not yet expired
    mgr.set_resize_fanout_suspended(true);
    REQUIRE(mgr.resize_fanout_suspended());
    process_lvgl(400); // debounce is 250ms
    for (int i = 0; i < 4; i++) {
        lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
        process_lvgl(400);
    }
    REQUIRE(g_resize_calls == 0);

    mgr.set_resize_fanout_suspended(false);
    lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
    process_lvgl(400);
    CHECK(g_resize_calls == 1);

    lv_obj_delete(screen); // drop the handler before mgr goes out of scope
}

TEST_CASE_METHOD(ResizeFixture,
                 "a destroyed DisplayManager leaves no debounce armed and leaves its screen",
                 "[display][rotation_probe][resize]") {
    // Both the timer and the screen's event callback dereference their DisplayManager.
    const void* mgr_addr = nullptr;
    lv_obj_t* screen = nullptr;
    {
        DisplayManager mgr;
        mgr_addr = &mgr;
        screen = attach_resize_handler(mgr);
        REQUIRE(event_cbs_pointing_at(screen, mgr_addr) == 2); // SIZE_CHANGED + DELETE
        lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
        process_lvgl(50); // timer armed, not yet expired
        REQUIRE(timers_pointing_into(mgr) == 1);
    }
    CHECK(event_cbs_pointing_at(screen, mgr_addr) == 0);
    process_lvgl(400); // past the debounce window
    lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
    process_lvgl(400);
    CHECK(g_resize_calls == 0);

    lv_obj_delete(screen);
}

TEST_CASE_METHOD(ResizeFixture, "shutdown detaches the resize handler and cancels the debounce",
                 "[display][rotation_probe][resize]") {
    DisplayManager mgr;
    lv_obj_t* screen = attach_resize_handler(mgr);
    lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
    process_lvgl(50);
    REQUIRE(timers_pointing_into(mgr) == 1);

    mgr.shutdown();

    CHECK(event_cbs_pointing_at(screen, &mgr) == 0);
    CHECK(timers_pointing_into(mgr) == 0);
    process_lvgl(400);
    CHECK(g_resize_calls == 0);

    lv_obj_delete(screen);
}

TEST_CASE_METHOD(ResizeFixture, "shutdown after the screen is deleted is safe",
                 "[display][rotation_probe][resize]") {
    DisplayManager mgr;
    lv_obj_t* screen = attach_resize_handler(mgr);
    REQUIRE(DisplayManagerTestAccess::resize_screen(mgr) == screen);

    lv_obj_delete(screen);
    CHECK(DisplayManagerTestAccess::resize_screen(mgr) == nullptr);

    mgr.shutdown();
}

TEST_CASE_METHOD(ResizeFixture, "A resize callback may register another during the fan-out",
                 "[display][rotation_probe][resize]") {
    DisplayManager mgr;
    lv_obj_t* screen = attach_resize_handler(mgr);
    g_registering_mgr = &mgr;
    g_registering_calls = 0;
    g_late_calls = 0;
    // The registering callback sits mid-vector and adds enough that the vector
    // reallocates, so the walk still has entries to read after it returns.
    for (auto cb : {cb_a, register_late_callbacks, cb_b, cb_c}) {
        mgr.register_resize_callback(cb);
    }

    lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
    process_lvgl(400);
    CHECK(g_registering_calls == 1);
    CHECK(g_resize_calls == 4); // count_resize + cb_a..cb_c
    CHECK(g_late_calls == 0);   // registered mid-fan-out: runs from the next resize

    lv_obj_send_event(screen, LV_EVENT_SIZE_CHANGED, nullptr);
    process_lvgl(400);
    CHECK(g_registering_calls == 2);
    CHECK(g_late_calls == 8);

    g_registering_mgr = nullptr;
    lv_obj_delete(screen);
}
