// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// TEST_MIRROR_OK: instantiates the shipped ui_xml/setting_*_row.xml components
//                 through lv_xml_create() and asserts on real LVGL geometry.
//                 ../lvgl_ui_test_fixture.h pulls in include/moonraker_api.h.

/**
 * @file test_setting_row_description_wrap.cpp
 * @brief Setting rows wrap long text inside the row; setting_toggle_row's `disabled` prop.
 *
 * A label left at content width lays out on one line and is clipped by its parent.
 * Wrapping needs width="100%" + long_mode="wrap" on the label and width="0" on the
 * flex_grow column above it.
 */

#include "../lvgl_ui_test_fixture.h"
#include "core/subject.h"
#include "lvgl.h"

#include "../catch_amalgamated.hpp"

namespace {

void no_op_cb(lv_event_t*) {}

/// Longest description actually shipped on a setting_toggle_row
/// (ui_xml/settings_safety_overlay.xml, row_allow_cold_extrude).
constexpr const char* kLongToggleDesc =
    "Run filament load/unload even when the nozzle is cold (for macros that heat the nozzle "
    "themselves)";

/// Width of the settings column the rows live in. Every consumer nests the row
/// under `<lv_obj width="100%" flex_flow="column" flex_grow="1" scrollable="true">`,
/// so a fixed-width column is a faithful stand-in. 380px is roughly what a
/// 480px-wide panel leaves after the setting_group margins.
constexpr int32_t kColumnW = 380;

class SettingRowWrapFixture : public LVGLUITestFixture {
  public:
    helix::Subject val_subject;
    helix::Subject dis_subject;

    SettingRowWrapFixture() {
        lv_xml_register_event_cb(nullptr, "test_row_wrap_noop", no_op_cb);
        val_subject.init_int(0);
        lv_xml_register_subject(nullptr, "test_row_wrap_val", &val_subject);
        dis_subject.init_int(0);
        lv_xml_register_subject(nullptr, "test_row_wrap_dis", &dis_subject);
    }

    ~SettingRowWrapFixture() override {
        val_subject.reset();
        dis_subject.reset();
    }

    /// A fixed-width, content-height column standing in for a settings list.
    lv_obj_t* make_column() {
        lv_obj_t* col = lv_obj_create(lv_screen_active());
        lv_obj_set_width(col, kColumnW);
        lv_obj_set_height(col, LV_SIZE_CONTENT);
        lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_style_pad_all(col, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(col, 0, LV_PART_MAIN);
        lv_obj_set_scrollable(col, false);
        return col;
    }

    static int32_t line_height(lv_obj_t* label) {
        const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
        REQUIRE(font != nullptr);
        return lv_font_get_line_height(font);
    }
};

/// Absolute screen coords. lv_obj_get_x2()/y2() are measured from the object's
/// OWN parent, so they cannot be compared between a label and the row above it.
lv_area_t coords_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

} // namespace

TEST_CASE_METHOD(SettingRowWrapFixture,
                 "setting_toggle_row (i) reveals the hidden description at a small breakpoint",
                 "[xml][settings][layout]") {
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int32_t saved_bp = lv_subject_get_int(bp);
    lv_subject_set_int(bp, 1); // small: description hidden, (i) shown

    lv_obj_t* col = make_column();
    const char* attrs[] = {"name",     "row_info",           "label",       "Switch spools",
                           "subject",  "test_row_wrap_val",  "disabled",    "test_row_wrap_dis",
                           "callback", "test_row_wrap_noop", "description", kLongToggleDesc,
                           nullptr};
    lv_obj_t* row = static_cast<lv_obj_t*>(lv_xml_create(col, "setting_toggle_row", attrs));
    REQUIRE(row != nullptr);
    lv_obj_update_layout(col);

    lv_obj_t* desc = lv_obj_find_by_name(row, "description");
    lv_obj_t* info_btn = lv_obj_find_by_name(row, "info_btn");
    REQUIRE(desc != nullptr);
    REQUIRE(info_btn != nullptr);
    REQUIRE(lv_obj_is_hidden(desc));
    REQUIRE_FALSE(lv_obj_is_hidden(info_btn));
    const int32_t closed_h = lv_obj_get_height(row);

    lv_obj_send_event(info_btn, LV_EVENT_CLICKED, nullptr);
    lv_obj_update_layout(col);

    CHECK_FALSE(lv_obj_is_hidden(desc));
    CHECK(lv_obj_get_height(lv_obj_get_parent(desc)) >= lv_obj_get_height(desc));
    CHECK(lv_obj_get_height(row) > closed_h);
    CHECK(coords_of(desc).y2 <= coords_of(row).y2);

    lv_obj_send_event(info_btn, LV_EVENT_CLICKED, nullptr);
    lv_obj_update_layout(col);
    CHECK(lv_obj_is_hidden(desc));
    CHECK(lv_obj_get_height(row) == closed_h);

    lv_subject_set_int(bp, saved_bp);
}
