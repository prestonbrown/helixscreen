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

TEST_CASE_METHOD(XMLTestFixture, "A ui_button's vertical padding is trimmed only at micro",
                 "[ui_button][button_padding]") {
    // A bare lv_button carries the theme's button padding and nothing else.
    lv_obj_t* reference = lv_button_create(test_screen());
    const int32_t theme_pad = pad_top(reference);
    REQUIRE(theme_pad > 0);
    // styles.action_cell is the AMS sidebar's action button: it sets its own pad_ver.
    const std::string xml = "<component><view extends=\"ui_button\" text=\"Go\">"
                            "<style name=\"styles.action_cell\"/></view></component>";
    lv_xml_component_unregister("test_padded_button");
    REQUIRE(lv_xml_register_component_from_data("test_padded_button", xml.c_str()) == LV_RESULT_OK);
    const int32_t own_pad = theme_manager_get_spacing("space_xxs");

    enum class Expect { Theme, Trimmed, Own };
    const struct {
        UiBreakpoint bp;
        Expect expect;
    } rows[] = {
        {UiBreakpoint::Tiny, Expect::Theme},   {UiBreakpoint::Small, Expect::Theme},
        {UiBreakpoint::Medium, Expect::Theme}, {UiBreakpoint::Micro, Expect::Trimmed},
        {UiBreakpoint::Micro, Expect::Own},    {UiBreakpoint::Small, Expect::Own},
    };
    for (const auto& row : rows) {
        CAPTURE(to_int(row.bp), static_cast<int>(row.expect));
        helix::test::ScopedBreakpoint scoped(row.bp);
        lv_obj_t* btn = row.expect == Expect::Own ? create_component("test_padded_button")
                                                  : make_button(test_screen());
        REQUIRE(btn != nullptr);
        if (row.expect == Expect::Trimmed) {
            CHECK(pad_top(btn) < theme_pad);
            CHECK(pad_bottom(btn) < theme_pad);
        } else {
            CHECK(pad_top(btn) == (row.expect == Expect::Own ? own_pad : theme_pad));
            CHECK(pad_bottom(btn) == (row.expect == Expect::Own ? own_pad : theme_pad));
        }
    }
}
