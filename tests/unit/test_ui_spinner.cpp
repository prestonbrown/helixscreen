// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_spinner.cpp
 * @brief Unit tests for ui_spinner.cpp - Reactive spinner widget
 *
 * A spinner's arc reads the shared StyleRole::Spinner style rather than an
 * inline color, so a theme change recolors every spinner in place.
 */

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/lvgl_assert_count.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

// Hidden spinners stop animating

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ui_spinner: a parked spinner restarts on its draw without moving mid-render",
                 "[ui_spinner]") {
    // The restart runs inside the draw, where changing an angle invalidates the arc
    // during rendering. The arc keeps the angles it parked on until the next tick.
    helix::test::LvglAssertCount asserts;

    lv_obj_t* box = lv_obj_create(test_screen());
    lv_obj_set_size(box, 200, 200);
    const char* attrs[] = {"size", "md", nullptr};
    lv_obj_t* spinner = static_cast<lv_obj_t*>(lv_xml_create(box, "spinner", attrs));
    REQUIRE(spinner != nullptr);

    lv_refr_now(nullptr);
    process_lvgl(600); // mid-cycle: both edges have left their first-frame angles
    lv_obj_set_hidden(box, true);
    process_lvgl(50);
    REQUIRE(lv_anim_get(spinner, nullptr) == nullptr);

    const lv_value_precise_t parked_start = lv_arc_get_angle_start(spinner);
    const lv_value_precise_t parked_end = lv_arc_get_angle_end(spinner);
    // The first frame starts the trailing edge at 0 and the leading edge at 45.
    REQUIRE(parked_start != 0);
    REQUIRE(parked_end != 45);

    lv_obj_set_hidden(box, false);
    lv_refr_now(nullptr);
    REQUIRE(lv_anim_get(spinner, nullptr) != nullptr);
    CHECK(lv_arc_get_angle_start(spinner) == parked_start);
    CHECK(lv_arc_get_angle_end(spinner) == parked_end);
    CHECK(asserts.count() == 0);

    lv_obj_delete(box);
}
