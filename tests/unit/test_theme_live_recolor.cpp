// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A theme switch and the palette walker against colors the XML author wrote
// inline. The engine records every inline `style_*` color written as a global
// `#const` or a literal; the switch re-resolves the `#const` ones, and the
// walker leaves every authored color alone while still theming the rest.

#include "../test_fixtures.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "lvgl/lvgl.h"
#include "theme_loader.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

namespace {

/// Puts the fixture's theme and mode back so later cases see what they expect.
struct RestoreTheme {
    helix::ThemeData theme = theme_manager_get_active_theme();
    bool dark = theme_manager_is_dark_mode();
    ~RestoreTheme() {
        theme_manager_apply_theme(theme, dark);
    }
};

uint32_t rgb(lv_color_t c) {
    return lv_color_to_u32(c) & 0xFFFFFF;
}

uint32_t hex(const std::string& s) {
    return rgb(theme_manager_parse_hex_color(s.c_str()));
}

uint32_t const_rgb(const char* name) {
    const char* v = lv_xml_get_const_silent(nullptr, name);
    REQUIRE(v != nullptr);
    return rgb(theme_manager_parse_hex_color(v));
}

uint32_t text_rgb(lv_obj_t* obj) {
    return rgb(lv_obj_get_style_text_color(obj, LV_PART_MAIN));
}

uint32_t bg_rgb(lv_obj_t* obj) {
    return rgb(lv_obj_get_style_bg_color(obj, LV_PART_MAIN));
}

lv_obj_t* named(lv_obj_t* root, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(root, name);
    REQUIRE(obj != nullptr);
    return obj;
}

} // namespace

namespace {

/// An int subject registered under `name` for the life of one test.
struct ScopedIntSubject {
    helix::Subject subject{};
    explicit ScopedIntSubject(const char* name, int32_t value) {
        subject.init_int(value);
        lv_xml_register_subject(nullptr, name, &subject);
    }
    ~ScopedIntSubject() {
        subject.reset();
    }
};

double contrast(uint32_t a, uint32_t b) {
    return helix::contrast_ratio(lv_color_hex(a), lv_color_hex(b));
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "a label's text color from a bound or component style beats the walker",
                 "[theme][xml]") {
    ScopedIntSubject sel("lr_bound_sel", 1);
    const char* xml = R"(<component>
  <styles>
    <style name="lr_accent_text" text_color="#primary"/>
  </styles>
  <view extends="lv_obj" width="300" height="300">
    <lv_label name="bound" text="Bound">
      <bind_style_if_eq name="lr_accent_text" subject="lr_bound_sel" ref_value="1"/>
    </lv_label>
    <lv_label name="styled" text="Styled"><style name="lr_accent_text"/></lv_label>
    <lv_obj name="dark" width="200" height="100" style_bg_opa="255" style_bg_color="0x000000">
      <text_body name="bound_on_dark" text="Bound">
        <bind_style_if_eq name="lr_accent_text" subject="lr_bound_sel" ref_value="1"/>
      </text_body>
      <text_body name="semantic_on_dark" text="Plain"/>
    </lv_obj>
  </view>
</component>)";
    REQUIRE(lv_xml_register_component_from_data("lr_bound_text", xml) == LV_RESULT_OK);
    lv_obj_t* root = create_component("lr_bound_text");
    REQUIRE(root != nullptr);
    const uint32_t primary = const_rgb("primary");
    REQUIRE(primary != const_rgb("text"));
    REQUIRE(primary != 0xFFFFFF);

    theme_apply_current_palette_to_tree(root);
    CHECK(text_rgb(named(root, "bound")) == primary);
    CHECK(text_rgb(named(root, "styled")) == primary);
    CHECK(text_rgb(named(root, "bound_on_dark")) == primary);
    // Only the shared semantic text style: the dark-ancestor rule still applies.
    CHECK(text_rgb(named(root, "semantic_on_dark")) == 0xFFFFFF);
}

// The Appearance overlay hands overlay_panel bg_color="#screen_bg", which
// reaches the panel root through the $bg_color prop; the header sits on that
// root, so its title and back arrow are only readable if the root follows.
TEST_CASE_METHOD(XMLTestFixture,
                 "an overlay open during a mode switch matches one built in the new mode",
                 "[theme][xml][overlay]") {
    RestoreTheme restore;
    const auto theme = helix::get_builtin_fallback_theme();
    theme_manager_apply_theme(theme, true);
    REQUIRE(hex(theme.dark.screen_bg) != hex(theme.light.screen_bg));
    REQUIRE(hex(theme.dark.card_bg) != hex(theme.light.card_bg));

    REQUIRE(register_component("header_bar"));
    REQUIRE(register_component("overlay_panel"));
    REQUIRE(lv_xml_register_component_from_data("lr_screen_bg_overlay", R"(<component>
  <view extends="overlay_panel" title="Appearance" bg_color="#screen_bg"/>
</component>)") == LV_RESULT_OK);
    REQUIRE(lv_xml_register_component_from_data("lr_default_bg_overlay", R"(<component>
  <view extends="overlay_panel" title="Default"/>
</component>)") == LV_RESULT_OK);

    lv_obj_t* open = create_component("lr_screen_bg_overlay");
    lv_obj_t* open_default = create_component("lr_default_bg_overlay");
    REQUIRE(open != nullptr);
    REQUIRE(open_default != nullptr);
    REQUIRE(bg_rgb(open) == hex(theme.dark.screen_bg));
    REQUIRE(bg_rgb(open_default) == hex(theme.dark.card_bg));

    theme_manager_apply_theme(theme, false);
    CHECK(bg_rgb(open) == hex(theme.light.screen_bg));
    CHECK(bg_rgb(open_default) == hex(theme.light.card_bg));

    lv_obj_t* fresh = create_component("lr_screen_bg_overlay");
    REQUIRE(fresh != nullptr);
    CHECK(bg_rgb(fresh) == hex(theme.light.screen_bg));
    CHECK(text_rgb(named(open, "header_title")) == text_rgb(named(fresh, "header_title")));
    CHECK(text_rgb(named(open, "back_icon")) == text_rgb(named(fresh, "back_icon")));
    INFO("back arrow contrast on the switched panel = "
         << contrast(text_rgb(named(open, "back_icon")), bg_rgb(open)));
    CHECK(contrast(text_rgb(named(open, "back_icon")), bg_rgb(open)) >= 3.0);
}

TEST_CASE_METHOD(XMLTestFixture, "motion rail tabs show the new mode's colors after a switch",
                 "[theme][xml][motion]") {
    RestoreTheme restore;
    const auto theme = helix::get_builtin_fallback_theme();
    theme_manager_apply_theme(theme, true);
    ScopedIntSubject active("lr_tab_active", 1);
    ScopedIntSubject idle("lr_tab_idle", 0);
    helix::Subject label_subject{};
    static char label_buf[32];
    label_subject.init_string(label_buf, nullptr, sizeof(label_buf), "Move");
    lv_xml_register_subject(nullptr, "lr_tab_label", &label_subject);

    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/components/zone_tab.xml") ==
            LV_RESULT_OK);
    // The motion panel's rail tabs, as ui_xml/motion_panel.xml instantiates them.
    const char* xml = R"(<component>
  <view extends="lv_obj" width="400" height="200">
    <zone_tab name="sel_tab" label_subject="lr_tab_label" active_subject="lr_tab_active" tab_index="0"
              icon="cursor_move" callback="on_motion_tab_clicked"
              selected_style="zone_tab_pill_selected" idle_style="zone_tab_pill_idle"
              content_selected_style="zone_tab_on_primary"/>
    <zone_tab name="idle_tab" label_subject="lr_tab_label" active_subject="lr_tab_idle" tab_index="1"
              icon="crosshairs_gps" callback="on_motion_tab_clicked"
              selected_style="zone_tab_pill_selected" idle_style="zone_tab_pill_idle"
              content_selected_style="zone_tab_on_primary"/>
  </view>
</component>)";
    REQUIRE(lv_xml_register_component_from_data("lr_motion_tabs", xml) == LV_RESULT_OK);
    lv_obj_t* root = create_component("lr_motion_tabs");
    REQUIRE(root != nullptr);
    lv_obj_t* sel_tab = named(root, "sel_tab");
    lv_obj_t* sel_label = named(sel_tab, "tab_label");
    REQUIRE(bg_rgb(sel_tab) == hex(theme.dark.primary));
    lv_obj_t* idle_tab = named(root, "idle_tab");
    REQUIRE(bg_rgb(idle_tab) == hex(theme.dark.card_bg));
    REQUIRE(hex(theme.light.card_bg) != hex(theme.light.elevated_bg));

    theme_manager_apply_theme(theme, false);
    // The selected pill's label is bound to zone_tab_on_primary, so it takes
    // the new mode's text_on_primary.
    const char* on_primary = lv_xml_get_const(nullptr, "text_on_primary");
    REQUIRE(on_primary != nullptr);
    const uint32_t want_text = rgb(theme_manager_parse_hex_color(on_primary));
    CHECK(bg_rgb(sel_tab) == hex(theme.light.primary));
    // An idle pill keeps its style's card fill.
    CHECK(bg_rgb(idle_tab) == hex(theme.light.card_bg));
    CHECK(text_rgb(sel_label) == want_text);
    INFO("light contrast label/pill = " << contrast(text_rgb(sel_label), bg_rgb(sel_tab)));
    CHECK(contrast(text_rgb(sel_label), bg_rgb(sel_tab)) >= 4.0);

    // A tab built after the switch takes the pill style as it is now.
    lv_obj_t* fresh = create_component("lr_motion_tabs");
    REQUIRE(fresh != nullptr);
    lv_obj_t* fresh_tab = named(fresh, "sel_tab");
    CHECK(bg_rgb(fresh_tab) == hex(theme.light.primary));
    lv_obj_t* fresh_label = named(fresh_tab, "tab_label");
    INFO(
        "fresh light contrast label/pill = " << contrast(text_rgb(fresh_label), bg_rgb(fresh_tab)));
    CHECK(contrast(text_rgb(fresh_label), bg_rgb(fresh_tab)) >= 4.0);

    label_subject.reset();
}
