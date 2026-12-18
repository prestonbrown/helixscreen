// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: cases for the test harness's own way of running LVGL's
// deferred deletes (test_helpers/pending_object_deletes.h).

#include "ui_toast_manager.h"

#include "../test_fixtures.h"
#include "../test_helpers/pending_object_deletes.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include "../catch_amalgamated.hpp"

namespace {

using helix::test::run_pending_object_deletes;

/// The probe view, whose <if> shows pd_off while pending_delete_flag reads 0.
lv_obj_t* probe_view() {
    lv_subject_t* flag = helix::test::xml_stand_in("pending_delete_flag", 0);
    lv_subject_set_int(flag, 0);
    REQUIRE(lv_xml_register_component_from_data(
                "pending_delete_probe",
                "<component><view extends=\"lv_obj\">"
                "<if cond=\"pending_delete_flag eq 1\"><lv_obj name=\"pd_on\"/><else/>"
                "<lv_obj name=\"pd_off\"/></if>"
                "</view></component>") == LV_RESULT_OK);
    lv_obj_t* view =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "pending_delete_probe", nullptr));
    REQUIRE(view != nullptr);
    REQUIRE(lv_obj_find_by_name(view, "pd_off") != nullptr);
    return view;
}

/// Replaces the probe view's branch. The rebuild is synchronous; the teardown
/// of the branch it replaces is not.
void flip_probe() {
    lv_subject_set_int(helix::test::xml_stand_in("pending_delete_flag", 0), 1);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "a rebuilt <if> branch stays parked until the deferred deletes run",
                 "[fixture][pending-deletes]") {
    const uint32_t before = lv_obj_get_child_count(lv_layer_top());
    lv_obj_t* view = probe_view();
    flip_probe();
    REQUIRE(lv_obj_find_by_name(view, "pd_on") != nullptr);

    // What the engine replaced is off the view and still alive, under the top
    // layer.
    REQUIRE(lv_obj_find_by_name(view, "pd_off") == nullptr);
    REQUIRE(lv_obj_find_by_name(lv_layer_top(), "pd_off") != nullptr);
    REQUIRE(lv_obj_get_child_count(lv_layer_top()) == before + 1);

    // A LVGL that moves its deferred deletes out of the helper's reach is
    // heard here, in every sweep.
    REQUIRE(run_pending_object_deletes() >= 1);
    CHECK(lv_obj_find_by_name(lv_layer_top(), "pd_off") == nullptr);
    CHECK(lv_obj_get_child_count(lv_layer_top()) == before);
}

TEST_CASE_METHOD(LVGLTestFixture, "a deleted widget's own timer deletions do not disturb the run",
                 "[fixture][pending-deletes]") {
    run_pending_object_deletes();
    const uint32_t before = lv_obj_get_child_count(lv_screen_active());

    // Two deferred deletes with a timer between them in LVGL's list, owned by
    // the first object: its delete handler removes that timer, the one a walk
    // would step to next. The newest timer is first in the list.
    struct Owned {
        lv_timer_t* timer;
        bool deleted = false;
    } owned;
    lv_obj_delete_async(lv_obj_create(lv_screen_active()));
    owned.timer = lv_timer_create([](lv_timer_t*) {}, 1000, nullptr);
    lv_obj_t* first = lv_obj_create(lv_screen_active());
    lv_obj_add_event_cb(
        first,
        [](lv_event_t* event) {
            auto* owned = static_cast<Owned*>(lv_event_get_user_data(event));
            lv_timer_delete(owned->timer);
            owned->deleted = true;
        },
        LV_EVENT_DELETE, &owned);
    lv_obj_delete_async(first);
    REQUIRE(helix::test::detail::lv_timer_after(helix::test::detail::lv_first_timer()) ==
            owned.timer);

    CHECK(run_pending_object_deletes() == 2);
    CHECK(owned.deleted);
    CHECK(lv_obj_get_child_count(lv_screen_active()) == before);
}

TEST_CASE_METHOD(LVGLTestFixture, "the deferred deletes run no other timer and no other async call",
                 "[fixture][pending-deletes]") {
    // Whatever an earlier case left pending goes first: nothing is deferred now.
    run_pending_object_deletes();
    CHECK(run_pending_object_deletes() == 0);

    int ticks = 0;
    lv_timer_t* due = lv_timer_create(
        [](lv_timer_t* timer) { ++*static_cast<int*>(lv_timer_get_user_data(timer)); }, 1000,
        &ticks);
    // Due now: a lv_timer_handler() runs it.
    lv_timer_ready(due);
    bool called = false;
    auto later = [](void* seen) { *static_cast<bool*>(seen) = true; };
    REQUIRE(lv_async_call(later, &called) == LV_RESULT_OK);
    lv_obj_delete_async(lv_obj_create(lv_screen_active()));

    CHECK(run_pending_object_deletes() == 1);
    CHECK(ticks == 0);
    CHECK_FALSE(called);

    // The timer was due and the call was queued all along: the tick takes both.
    lv_timer_handler();
    CHECK(ticks == 1);
    CHECK(called);
    lv_timer_delete(due);
}

TEST_CASE_METHOD(XMLTestFixture, "a case ends with its rebuilt branch parked",
                 "[fixture][pending-deletes]") {
    const uint32_t before = lv_obj_get_child_count(lv_layer_top());
    probe_view();
    flip_probe();
    REQUIRE(lv_obj_find_by_name(lv_layer_top(), "pd_off") != nullptr);
    REQUIRE(lv_obj_get_child_count(lv_layer_top()) == before + 1);
}

// With the case above it in one process, the file's cases in their order, this
// is what the fixture's teardown left behind. In a shard that holds only this
// one, nothing was parked to begin with.
TEST_CASE_METHOD(XMLTestFixture, "the branch a case parked is gone when the next one starts",
                 "[fixture][pending-deletes]") {
    CHECK(lv_obj_find_by_name(lv_layer_top(), "pd_off") == nullptr);
}

// The fixture reset tears down a toast system a case left up, and the toast
// stack it hands to a deferred delete is gone when the reset returns, so the
// next case's own toast is the only one on the top layer to find and close.
TEST_CASE_METHOD(XMLTestFixture, "a toast a case left up is gone once the fixture resets",
                 "[fixture][pending-deletes][toast]") {
    auto& toasts = ToastManager::instance();
    toasts.init();
    toasts.show(ToastSeverity::WARNING, "left up", 0);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_obj_find_by_name(lv_layer_top(), "toast_stack") != nullptr);

    HelixTestFixture::reset_all();

    CHECK(lv_obj_find_by_name(lv_layer_top(), "toast_stack") == nullptr);
}
