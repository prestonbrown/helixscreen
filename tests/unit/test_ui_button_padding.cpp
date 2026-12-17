// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A ui_button's vertical padding: the theme's everywhere but the micro breakpoint, where a
// 24px button must leave its 18px icon room, and whatever the button's own XML styles say.

#include "../test_fixtures.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "theme_manager.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

lv_obj_t* make_button(lv_obj_t* parent) {
    const char* attrs[] = {"text", "Go", nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ui_button", attrs));
}

int32_t pad_top(lv_obj_t* obj) {
    return lv_obj_get_style_pad_top(obj, LV_PART_MAIN);
}

int32_t pad_bottom(lv_obj_t* obj) {
    return lv_obj_get_style_pad_bottom(obj, LV_PART_MAIN);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "A ui_button keeps the theme's padding above micro",
                 "[ui_button][button_padding]") {
    // A bare lv_button carries the theme's button padding and nothing else.
    lv_obj_t* reference = lv_button_create(test_screen());
    const int32_t theme_pad = pad_top(reference);
    REQUIRE(theme_pad > 0);

    for (const auto bp : {UiBreakpoint::Tiny, UiBreakpoint::Small, UiBreakpoint::Medium}) {
        CAPTURE(to_int(bp));
        helix::test::ScopedBreakpoint scoped(bp);
        lv_obj_t* btn = make_button(test_screen());
        REQUIRE(btn != nullptr);
        CHECK(pad_top(btn) == theme_pad);
        CHECK(pad_bottom(btn) == theme_pad);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "A micro ui_button trims its padding below the theme's",
                 "[ui_button][button_padding]") {
    lv_obj_t* reference = lv_button_create(test_screen());
    const int32_t theme_pad = pad_top(reference);

    helix::test::ScopedBreakpoint scoped(UiBreakpoint::Micro);
    lv_obj_t* btn = make_button(test_screen());
    REQUIRE(btn != nullptr);
    CHECK(pad_top(btn) < theme_pad);
    CHECK(pad_bottom(btn) < theme_pad);
}

TEST_CASE_METHOD(XMLTestFixture, "A ui_button's own padding style outranks the micro trim",
                 "[ui_button][button_padding]") {
    // styles.action_cell is the AMS sidebar's action button: it sets its own pad_ver.
    const std::string xml = "<component><view extends=\"ui_button\" text=\"Go\">"
                            "<style name=\"styles.action_cell\"/></view></component>";
    lv_xml_component_unregister("test_padded_button");
    REQUIRE(lv_xml_register_component_from_data("test_padded_button", xml.c_str()) == LV_RESULT_OK);
    const int32_t own_pad = theme_manager_get_spacing("space_xxs");

    for (const auto bp : {UiBreakpoint::Micro, UiBreakpoint::Small}) {
        CAPTURE(to_int(bp));
        helix::test::ScopedBreakpoint scoped(bp);
        lv_obj_t* btn = create_component("test_padded_button");
        REQUIRE(btn != nullptr);
        CHECK(pad_top(btn) == own_pad);
        CHECK(pad_bottom(btn) == own_pad);
    }
}
