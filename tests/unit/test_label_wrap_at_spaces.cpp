// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: drives lib/lvgl as patched by patches/lvgl_label_wrap_at_spaces.patch and the
// helix-xml label parser
//
// Every wrapping label breaks only at spaces and hyphens (LV_TXT_BREAK_CHARS in lv_conf.h), so a
// number such as "3.00" or an identifier such as "[save_variables]" stays whole. A label set to
// wrap at spaces (lv_label_set_wrap_at_spaces, XML wrap_at_spaces) also keeps a hyphenated word
// whole, and the height the label measures for itself matches the lines it lays out.

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "helix-xml/src/xml/lv_xml_component.h"

#include "../catch_amalgamated.hpp"

namespace {

int32_t text_width(const lv_font_t* font, const char* txt) {
    lv_point_t size = {0, 0};
    lv_text_get_size(&size, txt, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
    return size.x;
}

lv_point_t letter_pos(lv_obj_t* label, uint32_t byte_id) {
    lv_point_t p = {0, 0};
    lv_label_get_letter_pos(label, byte_id, &p);
    return p;
}

// A wrapping label as wide as `fit`, a prefix of `text` that ends mid-word.
lv_obj_t* make_label(lv_obj_t* parent, const char* text, const char* fit) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_pad_all(label, 0, LV_PART_MAIN);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_WRAP);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    lv_obj_set_width(label, text_width(font, fit));
    lv_obj_set_height(label, LV_SIZE_CONTENT);
    lv_label_set_text(label, text);
    lv_obj_update_layout(label);
    return label;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A wrapping label keeps a decimal number and an identifier whole",
                 "[label][wrap_at_spaces]") {
    // Byte offsets: '3' of "3.00", the '0' after its '.', '[' and the 'v' after the '_'.
    constexpr const char* kText = "after 3.00 mm [save_variables]";
    constexpr uint32_t kThree = 6;
    constexpr uint32_t kDecimals = 8;
    constexpr uint32_t kOpenBracket = 14;
    constexpr uint32_t kVariables = 20;
    const lv_font_t* font =
        lv_obj_get_style_text_font(lv_label_create(test_screen()), LV_PART_MAIN);
    const int32_t line_h = lv_font_get_line_height(font);

    SECTION("a number does not break at its decimal point") {
        lv_obj_t* label = make_label(test_screen(), kText, "after 3.");
        REQUIRE(text_width(font, "after 3.0") > lv_obj_get_content_width(label));

        CHECK(letter_pos(label, kThree).x == 0);
        CHECK(letter_pos(label, kThree).y == line_h);
        CHECK(letter_pos(label, kDecimals).y == line_h);
    }

    SECTION("an identifier does not break at its underscore") {
        lv_obj_t* label = make_label(test_screen(), kText, "after 3.00 mm [save_");
        REQUIRE(text_width(font, "after 3.00 mm [save_v") > lv_obj_get_content_width(label));

        CHECK(letter_pos(label, kOpenBracket).x == 0);
        CHECK(letter_pos(label, kOpenBracket).y == line_h);
        CHECK(letter_pos(label, kVariables).y == line_h);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "A label wrapping at spaces keeps a hyphenated word on one line",
                 "[label][wrap_at_spaces]") {
    constexpr const char* kText = "Turn on auto-home first";
    // Byte offsets: 'a' of "auto-home", 'h' right after the '-', 'f' of "first".
    constexpr uint32_t kAuto = 8;
    constexpr uint32_t kHome = 13;
    constexpr uint32_t kFirst = 18;
    lv_obj_t* label = make_label(test_screen(), kText, "Turn on auto-");
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t line_h = lv_font_get_line_height(font);
    const int32_t w = lv_obj_get_content_width(label);

    // The width sits where the two rules disagree.
    REQUIRE(text_width(font, "Turn on auto-h") > w);
    REQUIRE(text_width(font, "auto-home") <= w);
    REQUIRE(text_width(font, "auto-home first") > w);
    REQUIRE(text_width(font, "home first") <= w);

    SECTION("stock wrapping breaks after the hyphen") {
        CHECK(lv_obj_get_height(label) == 2 * line_h);
        CHECK(letter_pos(label, kAuto).y == 0);
        CHECK(letter_pos(label, kHome).x == 0);
        CHECK(letter_pos(label, kHome).y == line_h);
        CHECK(letter_pos(label, kFirst).y == line_h);
    }

    SECTION("wrapping at spaces moves the whole word down") {
        lv_label_set_wrap_at_spaces(label, true);
        lv_obj_update_layout(label);

        CHECK(lv_obj_get_height(label) == 3 * line_h);
        CHECK(letter_pos(label, kAuto).x == 0);
        CHECK(letter_pos(label, kAuto).y == line_h);
        CHECK(letter_pos(label, kHome).y == line_h);
        CHECK(letter_pos(label, kFirst).x == 0);
        CHECK(letter_pos(label, kFirst).y == 2 * line_h);
    }

    SECTION("turning it back off restores the stock layout") {
        lv_label_set_wrap_at_spaces(label, true);
        lv_obj_update_layout(label);
        lv_label_set_wrap_at_spaces(label, false);
        lv_obj_update_layout(label);

        CHECK(lv_obj_get_height(label) == 2 * line_h);
        CHECK(letter_pos(label, kHome).x == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "A word wider than a space-wrapping label still breaks",
                 "[label][wrap_at_spaces]") {
    lv_obj_t* label = lv_label_create(test_screen());
    lv_obj_set_style_pad_all(label, 0, LV_PART_MAIN);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t line_h = lv_font_get_line_height(font);
    lv_obj_set_width(label, text_width(font, "[save_var"));
    lv_obj_set_height(label, LV_SIZE_CONTENT);
    lv_label_set_wrap_at_spaces(label, true);
    lv_label_set_text(label, "[save_variables]");
    lv_obj_update_layout(label);

    REQUIRE(text_width(font, "[save_vari") > lv_obj_get_content_width(label));
    CHECK(lv_obj_get_height(label) == 2 * line_h);
    CHECK(letter_pos(label, 9).x == 0); // 'i': the first letter that did not fit
    CHECK(letter_pos(label, 9).y == line_h);
}

TEST_CASE_METHOD(XMLTestFixture, "wrap_at_spaces in XML sets the label's wrap rule",
                 "[label][wrap_at_spaces][xml]") {
    const char* xml = R"(<component>
  <view extends="lv_obj" width="400" height="300">
    <lv_label name="plain_on" text="x" wrap_at_spaces="true"/>
    <text_body name="body_on" text="x" wrap_at_spaces="true"/>
    <text_small name="small_off" text="x" wrap_at_spaces="false"/>
    <text_body name="body_default" text="x"/>
  </view>
</component>)";
    REQUIRE(lv_xml_register_component_from_data("wrap_at_spaces_probe", xml) == LV_RESULT_OK);
    lv_obj_t* root = create_component("wrap_at_spaces_probe");
    REQUIRE(root != nullptr);

    CHECK(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "plain_on")));
    CHECK(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "body_on")));
    CHECK_FALSE(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "small_off")));
    CHECK_FALSE(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "body_default")));
}
