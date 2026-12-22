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

#include <vector>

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

TEST_CASE_METHOD(LVGLTestFixture, "A wrapping label starts its lines where its rule allows",
                 "[label][wrap_at_spaces]") {
    struct Probe {
        uint32_t byte; ///< offset into the text
        int line;
        bool starts_line;
    };
    struct Row {
        const char* name;
        const char* text;
        const char* fit;  ///< the label is as wide as this prefix, which ends mid-word
        const char* over; ///< a longer prefix that must not fit
        bool at_spaces;
        int lines; ///< 0: height not asserted
        std::vector<Probe> probes;
    };
    constexpr const char* kCode = "after 3.00 mm [save_variables]";
    constexpr const char* kHyphen = "Turn on auto-home first";
    // Byte offsets in kCode: 6 '3' of "3.00", 8 the '0' after its '.', 14 '[', 20 'v' after '_'.
    // In kHyphen: 8 'a' of "auto-home", 13 'h' after the '-', 18 'f' of "first".
    const Row row = GENERATE_COPY(values<Row>({
        {"a number keeps its decimal point",
         kCode,
         "after 3.",
         "after 3.0",
         false,
         0,
         {{6, 1, true}, {8, 1, false}}},
        {"an identifier keeps its underscore",
         kCode,
         "after 3.00 mm [save_",
         "after 3.00 mm [save_v",
         false,
         0,
         {{14, 1, true}, {20, 1, false}}},
        {"stock wrapping breaks after a hyphen",
         kHyphen,
         "Turn on auto-",
         "Turn on auto-h",
         false,
         2,
         {{8, 0, false}, {13, 1, true}, {18, 1, false}}},
        {"at spaces, the hyphenated word moves down whole",
         kHyphen,
         "Turn on auto-",
         "Turn on auto-h",
         true,
         3,
         {{8, 1, true}, {13, 1, false}, {18, 2, true}}},
        {"at spaces, a word wider than the label still breaks",
         "[save_variables]",
         "[save_var",
         "[save_vari",
         true,
         2,
         {{9, 1, true}}},
    }));
    INFO(row.name);
    lv_obj_t* label = make_label(test_screen(), row.text, row.fit);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t line_h = lv_font_get_line_height(font);
    lv_label_set_wrap_at_spaces(label, row.at_spaces);
    lv_obj_update_layout(label);
    REQUIRE(text_width(font, row.over) > lv_obj_get_content_width(label));

    if (row.lines)
        CHECK(lv_obj_get_height(label) == row.lines * line_h);
    for (const Probe& probe : row.probes) {
        CAPTURE(probe.byte);
        CHECK(letter_pos(label, probe.byte).y == probe.line * line_h);
        CHECK((letter_pos(label, probe.byte).x == 0) == probe.starts_line);
    }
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
