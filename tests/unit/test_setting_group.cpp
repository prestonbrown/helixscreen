// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/xml_stand_in_subject.h"
#include "../ui_test_utils.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "setting_group.h"
#include "test_fixtures.h"

#include "../catch_amalgamated.hpp"

// Recursively find the first lv_label descendant whose text equals `text`.
// Type-guards the get_text() call so non-label nodes don't emit warnings.
static lv_obj_t* find_label_with_text(lv_obj_t* obj, const std::string& text) {
    if (lv_obj_check_type(obj, &lv_label_class) && UITest::get_text(obj) == text)
        return obj;
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* found = find_label_with_text(lv_obj_get_child(obj, i), text);
        if (found)
            return found;
    }
    return nullptr;
}

// Fixture that registers the setting_group widget (mirrors SplitButtonXmlFixture).
class SettingGroupFixture : public XMLTestFixture {
  public:
    SettingGroupFixture() : XMLTestFixture() {
        setting_group_register();
    }
};

TEST_CASE_METHOD(SettingGroupFixture,
                 "setting_group: clips its corners only while a focus ring reaches one",
                 "[setting_group]") {
    auto* group = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_group", nullptr));
    REQUIRE(group != nullptr);
    REQUIRE(lv_obj_get_style_radius(group, LV_PART_MAIN) > 0);
    auto make_row = [](lv_obj_t* parent) {
        lv_obj_t* row = lv_button_create(parent);
        lv_obj_set_size(row, LV_PCT(100), 40);
        return row;
    };
    lv_obj_t* first = make_row(group);
    lv_obj_t* middle = make_row(group);
    lv_obj_t* wrapper = lv_obj_create(group);
    lv_obj_set_size(wrapper, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(wrapper, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(wrapper, 0, LV_PART_MAIN);
    lv_obj_t* last_nested = make_row(wrapper);
    lv_obj_update_layout(test_screen());

    auto clips = [group] { return lv_obj_get_style_clip_corner(group, LV_PART_MAIN); };

    lv_obj_add_state(first, LV_STATE_FOCUSED);
    REQUIRE(clips());
    // Focus moving onto a middle row drops the clip.
    lv_obj_add_state(middle, LV_STATE_FOCUSED);
    lv_obj_remove_state(first, LV_STATE_FOCUSED);
    REQUIRE_FALSE(clips());
    // The focused middle row becomes the last one.
    lv_obj_set_hidden(wrapper, true);
    lv_obj_update_layout(test_screen());
    REQUIRE(clips());
    lv_obj_remove_state(middle, LV_STATE_FOCUSED);
    lv_obj_set_hidden(wrapper, false);
    lv_obj_update_layout(test_screen());

    lv_obj_add_state(last_nested, LV_STATE_FOCUSED);
    REQUIRE(clips());
    lv_obj_remove_state(last_nested, LV_STATE_FOCUSED);

    lv_obj_t* late = make_row(group);
    lv_obj_update_layout(test_screen());
    lv_obj_add_state(late, LV_STATE_FOCUSED);
    REQUIRE(clips());
}

TEST_CASE_METHOD(SettingGroupFixture, "setting_group: divider count skips hidden children",
                 "[setting_group]") {
    auto* group = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_group", nullptr));
    REQUIRE(group != nullptr);

    // Three visible children -> two dividers (one above each after the first).
    lv_obj_t* a = lv_obj_create(group);
    lv_obj_t* b = lv_obj_create(group);
    lv_obj_t* c = lv_obj_create(group);
    (void)a;
    (void)c;
    process_lvgl(50);
    REQUIRE(setting_group_divider_count(group) == 2);

    // Hide the middle child -> one divider.
    lv_obj_set_hidden(b, true);
    process_lvgl(50);
    REQUIRE(setting_group_divider_count(group) == 1);

    // Hide all but one -> zero dividers.
    lv_obj_set_hidden(c, true);
    process_lvgl(50);
    REQUIRE(setting_group_divider_count(group) == 0);
}

// A section whose every row is hidden hides its header too, and shows it again
// the moment any row returns (Advanced's sections gate rows on capabilities).
TEST_CASE_METHOD(SettingGroupFixture, "setting_group: header follows whether any row shows",
                 "[setting_group]") {
    auto* group = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_group", nullptr));
    REQUIRE(group != nullptr);
    lv_obj_t* header = lv_obj_create(group);
    lv_obj_set_name(header, "setting_group_header");
    lv_obj_set_height(header, 30);
    lv_obj_t* row_a = lv_obj_create(group);
    lv_obj_set_height(row_a, 40);
    lv_obj_t* row_b = lv_obj_create(group);
    lv_obj_set_height(row_b, 40);
    lv_obj_update_layout(test_screen());
    CHECK_FALSE(lv_obj_is_hidden(header));

    SECTION("one row still showing keeps the header") {
        lv_obj_set_hidden(row_a, true);
        lv_obj_update_layout(test_screen());
        CHECK_FALSE(lv_obj_is_hidden(header));
        CHECK_FALSE(lv_obj_has_state(group, LV_STATE_USER_1));
    }

    SECTION("every row hidden hides the header and collapses the card") {
        lv_obj_set_hidden(row_a, true);
        lv_obj_set_hidden(row_b, true);
        lv_obj_update_layout(test_screen());
        CHECK(lv_obj_is_hidden(header));
        CHECK(lv_obj_has_state(group, LV_STATE_USER_1));
        CHECK(lv_obj_get_style_margin_bottom(group, LV_PART_MAIN) == 0);

        // A row coming back brings the header with it.
        lv_obj_set_hidden(row_b, false);
        lv_obj_update_layout(test_screen());
        CHECK_FALSE(lv_obj_is_hidden(header));
        CHECK_FALSE(lv_obj_has_state(group, LV_STATE_USER_1));
    }

    SECTION("a visible wrapper with nothing inside counts as no row") {
        lv_obj_set_hidden(row_a, true);
        lv_obj_set_height(row_b, LV_SIZE_CONTENT);
        lv_obj_set_style_pad_all(row_b, 0, LV_PART_MAIN);
        lv_obj_set_style_border_width(row_b, 0, LV_PART_MAIN);
        lv_obj_update_layout(test_screen());
        CHECK(lv_obj_is_hidden(header));
    }
}
