// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: cases for the test harness's own way of running LVGL's
// deferred deletes (test_helpers/pending_object_deletes.h).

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
