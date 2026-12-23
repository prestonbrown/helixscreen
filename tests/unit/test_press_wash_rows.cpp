// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_press_wash_rows.cpp
 * @brief List and picker rows that C++ creates per item press with the shared wash
 *
 * Each of these rows is an XML component instantiated from C++ once per item.
 * Its pressed feedback is styles.press_wash (ui_xml/styles.xml), so every row
 * here must paint exactly that while pressed and something else at rest
 * (prestonbrown/helixscreen#1297). The widget catalog row and the material
 * temperatures row are covered through their own screens, in
 * test_widget_catalog_categories.cpp and test_material_temps_chamber.cpp.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/job_queue_modal_test_access.h"
#include "../test_helpers/power_device_widget_test_access.h"
#include "../test_helpers/press_wash_probe.h"
#include "device_display_name.h"
#include "moonraker_types.h"
#include "panel_widget_registry.h"
#include "power_device_state.h"
#include "power_device_widget.h"
#include "theme_manager.h"
#include "widget_resolution.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::has_own_click_handler;

namespace {

lv_obj_t* create_row(lv_obj_t* parent, const char* component, const char** attrs = nullptr) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, component, attrs));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A job queue row starts its job and its trash icon removes it",
                 "[press_wash][job_queue][1297]") {
    JobQueueModalTestAccess::register_callbacks();
    lv_event_cb_t start = lv_xml_get_event_cb(nullptr, "on_jq_row_start");
    lv_event_cb_t remove = lv_xml_get_event_cb(nullptr, "on_jq_row_delete");
    REQUIRE(start != nullptr);
    REQUIRE(remove != nullptr);

    lv_obj_t* row = create_row(test_screen(), "job_queue_row");
    REQUIRE(row != nullptr);
    CHECK(has_own_click_handler(row, start));

    // The trash icon reads its job from the row it sits directly in, and stops
    // its own tap so removing a job never also starts it.
    lv_obj_t* trash = lv_obj_find_by_name(row, "job_delete");
    REQUIRE(trash != nullptr);
    CHECK(lv_obj_get_parent(trash) == row);
    CHECK(has_own_click_handler(trash, remove));
    CHECK(lv_obj_is_clickable(trash));
    CHECK_FALSE(lv_obj_is_event_bubble(trash));
}
