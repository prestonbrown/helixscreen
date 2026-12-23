// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/pending_object_deletes.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"

#include "../catch_amalgamated.hpp"

using helix::test::run_pending_object_deletes;

// TEST_MIRROR_OK: exercises patches/lvgl_obj_event_null_guards.patch, shipped LVGL code with
//                 no HelixScreen header to include
//
// The object event accessors bail on a NULL object instead of faulting on it.
//
// Every accessor in lv_obj_event.c opens with LV_ASSERT_NULL(obj) and then
// reads obj->spec_attr. LV_ASSERT_NULL is compiled out of release builds
// entirely, and this tree's LV_ASSERT_HANDLER logs and continues rather than
// halting, so in BOTH build kinds a NULL object reaches the field load and
// faults at address 0. A widget pointer zeroed between a deferred callback
// being queued and running arrives exactly that way.
//
// The guards in patches/lvgl_obj_event_null_guards.patch return the function's empty value
// and report the call through helix_lvgl_anomaly(). Without them this process SIGSEGVs.

namespace {

int g_calls = 0;

void counting_cb(lv_event_t*) {
    ++g_calls;
}

} // namespace

class ObjEventNullObjFixture : public LVGLTestFixture {
  public:
    lv_obj_t* obj = nullptr;
    lv_event_dsc_t* dsc = nullptr;

    ObjEventNullObjFixture() {
        g_calls = 0;
        obj = lv_obj_create(test_screen());
        dsc = lv_obj_add_event_cb(obj, counting_cb, LV_EVENT_CLICKED, nullptr);
        REQUIRE(dsc != nullptr);
    }
};

TEST_CASE_METHOD(ObjEventNullObjFixture, "Event accessors bail on NULL and serve a live object",
                 "[lvgl][event][null_obj]") {
    // Each of these reads obj->spec_attr without the guard.
    CHECK(lv_obj_get_event_count(nullptr) == 0);
    CHECK(lv_obj_get_event_dsc(nullptr, 0) == nullptr);
    CHECK(lv_obj_remove_event(nullptr, 0) == false);
    CHECK(lv_obj_remove_event_dsc(nullptr, dsc) == false);
    CHECK(lv_obj_remove_event_cb(nullptr, counting_cb) == 0);
    CHECK(lv_obj_remove_event_cb_with_user_data(nullptr, counting_cb, nullptr) == 0);
    CHECK(lv_obj_remove_event_dsc(obj, nullptr) == false);

    // A guard that swallowed every call would pass the NULL checks alone.
    REQUIRE(lv_obj_get_event_count(obj) == 1);
    CHECK(lv_obj_get_event_dsc(obj, 0) == dsc);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    CHECK(g_calls == 1);
    CHECK(lv_obj_remove_event_cb(obj, counting_cb) == 1);
    CHECK(lv_obj_get_event_count(obj) == 0);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
    CHECK(g_calls == 1);
}

// TEST_MIRROR_OK: cases for the test harness's own way of running LVGL's
// deferred deletes (test_helpers/pending_object_deletes.h).

namespace {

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
