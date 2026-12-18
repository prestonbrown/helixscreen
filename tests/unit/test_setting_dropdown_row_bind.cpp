// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_setting_dropdown_row_bind.cpp
 * @brief setting_dropdown_row with a data list: options and selection both bound.
 */

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "core/subject.h"
#include "core/update_queue.h"

#include <string>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLUITestFixture,
                 "setting_dropdown_row shows the bound selection of a bound option list",
                 "[setting_dropdown_row][web_setup]") {
    // Static: the XML registry keeps the pointers after the test.
    static char buf[64];
    static helix::Subject options;
    static helix::Subject selected;
    options.init_string(buf, "alpha\nbeta\ngamma");
    selected.init_int(2);
    lv_xml_register_subject(nullptr, "test_dd_options", &options);
    lv_xml_register_subject(nullptr, "test_dd_selected", &selected);

    const char* attrs[] = {"name",          "row_test",         "label",
                           "Pick",          "bind_options",     "test_dd_options",
                           "bind_selected", "test_dd_selected", nullptr};
    auto* row =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "setting_dropdown_row", attrs));
    REQUIRE(row != nullptr);
    lv_obj_t* dd = lv_obj_find_by_name(row, "dropdown");
    REQUIRE(dd != nullptr);
    CHECK(lv_dropdown_get_option_count(dd) == 3);
    // Selected at creation, not reset by the list arriving after it.
    CHECK(lv_dropdown_get_selected(dd) == 2);

    // A new list keeps the selection; a new selection moves it.
    lv_subject_set_string(&options, "alpha\nbeta\ngamma\ndelta");
    CHECK(lv_dropdown_get_option_count(dd) == 4);
    CHECK(lv_dropdown_get_selected(dd) == 2);
    lv_subject_set_int(&selected, 3);
    CHECK(lv_dropdown_get_selected(dd) == 3);

    lv_obj_delete(row);
    helix::ui::UpdateQueue::instance().drain();
}
