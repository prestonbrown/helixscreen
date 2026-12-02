// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"
#include "ui_button.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_int_subject.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

// The Operations card at the landscape row heights filament_panel.xml passes:
// 26 at Micro, 42 at Tiny. The card is as wide as the panel's right column.
lv_obj_t* make_operations_card(lv_obj_t* parent, const char* row_height) {
    const char* attrs[] = {"row_height", row_height, "length_height", row_height,
                           "width",      "250",      nullptr};
    lv_obj_t* card =
        static_cast<lv_obj_t*>(lv_xml_create(parent, "filament_operations_group", attrs));
    REQUIRE(card != nullptr);
    lv_obj_update_layout(parent);
    return card;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "Operations button labels fit a 480x272 row",
                 "[filament][layout]") {
    helix::test::ScopedBreakpoint micro(UiBreakpoint::Micro);
    lv_obj_t* card = make_operations_card(test_screen(), "26");
    for (const char* name : {"btn_load", "btn_unload", "btn_purge"}) {
        INFO(name);
        lv_obj_t* btn = lv_obj_find_by_name(card, name);
        REQUIRE(btn != nullptr);
        lv_obj_t* label = ui_button_get_label(btn);
        REQUIRE(label != nullptr);
        lv_area_t b;
        lv_area_t l;
        lv_obj_get_coords(btn, &b);
        lv_obj_get_coords(label, &l);
        REQUIRE(lv_area_get_height(&b) == 26);
        CHECK(l.y1 >= b.y1);
        CHECK(l.y2 <= b.y2);
    }
    lv_obj_delete(card);
}

// An action button shows its icon only where it fits beside the label, never
// above it. Where it does not fit the label stands alone, whole.
TEST_CASE_METHOD(LVGLUITestFixture, "Operations buttons never put the icon above the label",
                 "[filament][layout]") {
    helix::test::ScopedBreakpoint tiny(UiBreakpoint::Tiny);
    for (const char* width : {"250", "400"}) {
        INFO("card width " << width);
        const char* attrs[] = {"row_height", "42", "length_height", "42", "width", width, nullptr};
        lv_obj_t* card = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "filament_operations_group", attrs));
        REQUIRE(card != nullptr);
        lv_obj_update_layout(test_screen());
        for (const char* name : {"btn_load", "btn_unload", "btn_purge"}) {
            INFO(name);
            lv_obj_t* btn = lv_obj_find_by_name(card, name);
            REQUIRE(btn != nullptr);
            lv_obj_t* icon = ui_button_get_icon(btn);
            lv_obj_t* label = ui_button_get_label(btn);
            REQUIRE(icon != nullptr);
            REQUIRE(label != nullptr);
            lv_area_t b;
            lv_area_t l;
            lv_obj_get_coords(btn, &b);
            lv_obj_get_coords(label, &l);
            CHECK(l.x1 >= b.x1);
            CHECK(l.x2 <= b.x2);
            if (!lv_obj_has_flag(icon, LV_OBJ_FLAG_HIDDEN)) {
                lv_area_t i;
                lv_obj_get_coords(icon, &i);
                CHECK(i.x1 >= b.x1);
                CHECK(i.x2 < l.x1);
                CHECK(i.y1 < l.y2);
                CHECK(i.y2 > l.y1);
            } else {
                // Only a narrow card drops the icon.
                CHECK(std::string(width) == "250");
            }
        }
        lv_obj_delete(card);
    }
}

// The Material card's layout <if> reads ui_breakpoint. A size change that keeps
// the 3x2 grid leaves the presets as they are, the same widgets; one that moves
// to a single row builds them anew.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "A screen size that keeps the Material layout leaves its presets in place",
                 "[filament][layout][xml]") {
    helix::test::ScopedIntSubject landscape("ui_is_portrait", 0);
    helix::test::ScopedIntSubject breakpoint("ui_breakpoint", 3);
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    lv_obj_t* card =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "filament_material_group", nullptr));
    REQUIRE(card != nullptr);
    process_lvgl(30);
    REQUIRE(lv_obj_find_by_name(card, "preset_grid") != nullptr);
    lv_obj_t* abs = lv_obj_find_by_name(card, "preset_abs");
    REQUIRE(abs != nullptr);

    lv_subject_set_int(bp, 4);
    process_lvgl(30);
    CHECK(lv_obj_find_by_name(card, "preset_abs") == abs);

    lv_subject_set_int(bp, 1);
    process_lvgl(30);
    CHECK(lv_obj_find_by_name(card, "preset_grid") == nullptr);
    CHECK(lv_obj_find_by_name(card, "spool_preset_row") != nullptr);
    lv_obj_delete(card);
}
