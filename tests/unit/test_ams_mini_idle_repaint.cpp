// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_mini_idle_repaint.cpp
 * @brief A row label given the text it already shows repaints nothing.
 */

#include "ui_row_text.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/invalidation_count.h"
#include "lvgl/src/widgets/label/lv_label_private.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::test::invalidations_during;

TEST_CASE_METHOD(LVGLTestFixture,
                 "set_row_label_text: a dotted label given its own text repaints nothing",
                 "[ui_row_text][idle_repaint]") {
    lv_obj_t* row = lv_obj_create(test_screen());
    lv_obj_set_size(row, 200, 40);
    lv_obj_t* label = lv_label_create(row);
    lv_obj_set_name(label, "name");
    lv_obj_set_width(label, 40);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_DOTS);
    lv_label_set_max_lines(label, 1);
    const char* full = "Polymaker PolyTerra PLA Charcoal Black";
    helix::ui::set_row_label_text(row, "name", full);
    lv_refr_now(nullptr);
    REQUIRE(std::string(lv_label_get_text(label)) != full); // LVGL dotted it in place

    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", full); }) ==
          0);
    // Same visible start, different name: still set.
    const char* other = "Polymaker PolyTerra PLA Cotton White";
    CHECK(invalidations_during(row, [&] { helix::ui::set_row_label_text(row, "name", other); }) >
          0);
    CHECK(helix::ui::label_text_is(label, other));
    CHECK_FALSE(helix::ui::label_text_is(label, full));

    // A translated label equal to the text is still set, dropping its tag.
    lv_label_set_translation_tag(label, "PETG");
    const std::string shown = lv_label_get_text(label);
    helix::ui::set_row_label_text(row, "name", shown.c_str());
    CHECK(reinterpret_cast<lv_label_t*>(label)->translation_tag == nullptr);
}
