// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: draws the shipped ui_xml

#include "../lvgl_ui_test_fixture.h"
#include "helix-xml/src/xml/lv_xml.h"

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLUITestFixture, "only a visible estimate bar keeps an animation running",
                 "[progress_bar]") {
    const char* attrs[] = {"width", "200", nullptr};
    auto* estimate =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "progress_bar_estimate", attrs));
    auto* plain = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "progress_bar", attrs));
    REQUIRE(estimate != nullptr);
    REQUIRE(plain != nullptr);

    lv_refr_now(nullptr);
    // The sweep is keyed on the bar, so only the estimate bar owns one.
    CHECK(lv_anim_get(estimate, nullptr) != nullptr);
    CHECK(lv_anim_get(plain, nullptr) == nullptr);

    // At a non-zero estimate it still sweeps: the value may sit still.
    lv_bar_set_value(estimate, 40, LV_ANIM_OFF);
    lv_refr_now(nullptr);
    CHECK(lv_anim_get(estimate, nullptr) != nullptr);

    lv_obj_set_hidden(estimate, true);
    process_lvgl(100);
    CHECK(lv_anim_get(estimate, nullptr) == nullptr);

    lv_obj_set_hidden(estimate, false);
    lv_refr_now(nullptr);
    CHECK(lv_anim_get(estimate, nullptr) != nullptr);

    // A full bar has no unfilled span left to sweep.
    lv_bar_set_value(estimate, 100, LV_ANIM_OFF);
    process_lvgl(100);
    CHECK(lv_anim_get(estimate, nullptr) == nullptr);
    lv_refr_now(nullptr);
    CHECK(lv_anim_get(estimate, nullptr) == nullptr);
}
