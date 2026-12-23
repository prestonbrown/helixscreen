// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_scale_layout.cpp
 * @brief The UI scale moves the whole layout together.
 *
 * Under a UI scale s the tier is chosen from the display size divided by s, and
 * every px token and font of that tier is multiplied by s. A 1920x1200 panel at
 * 150% therefore lays out as 1280x800 does, one and a half times larger. These
 * cases pin the parts that have to agree for that to hold: the tier choice, the
 * font tokens (whatever they are named), the px consts a component declares for
 * itself, the literal lengths the XML engine scales as it parses, and the
 * print-select card bounds.
 */

#include "ui_breakpoint.h"
#include "ui_fonts.h"
#include "ui_panel_print_select.h"
#include "ui_switch.h"

#include "../test_fixtures.h"
#include "asset_manager.h"
#include "border_radius_sizes.h"
#include "display_metrics.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "helix-xml/src/xml/lv_xml_px_scale.h"
#include "lvgl/lvgl.h"
#include "render_theme.h"
#include "theme_manager.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::choose_card_columns;
using helix::DisplayMetrics;
using helix::UiBreakpoint;

namespace {

/// Puts the shared display at @p w x @p h under UI scale @p scale with the
/// theme's tokens and fonts resolved for it, and restores the test display at
/// scale 1.0 afterwards.
class ScopedScaledDisplay {
  public:
    ScopedScaledDisplay(int32_t w, int32_t h, double scale) {
        DisplayMetrics::set_active_scale(scale);
        lv_display_set_resolution(lv_display_get_default(), w, h);
        theme_manager_refresh_layout_constants(lv_display_get_default());
    }
    ~ScopedScaledDisplay() {
        DisplayMetrics::set_active_scale(1.0);
        lv_display_set_resolution(lv_display_get_default(), kTestDisplayWidth, kTestDisplayHeight);
        theme_manager_refresh_layout_constants(lv_display_get_default());
    }
    ScopedScaledDisplay(const ScopedScaledDisplay&) = delete;
    ScopedScaledDisplay& operator=(const ScopedScaledDisplay&) = delete;
};

/// The UI scale for one scope, back to 1.0 however the scope ends.
class ScopedScale {
  public:
    explicit ScopedScale(double scale) {
        DisplayMetrics::set_active_scale(scale);
    }
    ~ScopedScale() {
        DisplayMetrics::set_active_scale(1.0);
    }
    ScopedScale(const ScopedScale&) = delete;
    ScopedScale& operator=(const ScopedScale&) = delete;
};

std::string global_const(const char* name) {
    const char* v = lv_xml_get_const(nullptr, name);
    REQUIRE(v != nullptr);
    return v;
}

} // namespace

TEST_CASE("layout_px divides device pixels by the UI scale", "[ui_scale][display_metrics]") {
    CHECK(DisplayMetrics::layout_px(1200, 1.5) == 800);
    CHECK(DisplayMetrics::layout_px(1920, 1.5) == 1280);
    CHECK(DisplayMetrics::layout_px(1080, 1.8) == 600);
    CHECK(DisplayMetrics::layout_px(1201, 1.5) == 801);
    // No scale, or a value the UI never uses, leaves the pixels alone.
    CHECK(DisplayMetrics::layout_px(1200, 1.0) == 1200);
    CHECK(DisplayMetrics::layout_px(1200, 0.5) == 1200);
    CHECK(DisplayMetrics::layout_px(1200, 0.0) == 1200);
}

TEST_CASE_METHOD(LVGLTestFixture, "The tier comes from the display size divided by the UI scale",
                 "[ui_scale][breakpoints]") {
    struct Case {
        int32_t w, h;
        double scale;
        UiBreakpoint cramped;
        UiBreakpoint vertical;
    };
    const Case cases[] = {
        // The tablet at 150% lays out as 1280x800 does.
        {1920, 1200, 1.5, UiBreakpoint::XLarge, UiBreakpoint::XLarge},
        {1280, 800, 1.0, UiBreakpoint::XLarge, UiBreakpoint::XLarge},
        // Unscaled panels keep the tier their pixels pick.
        {1920, 1200, 1.0, UiBreakpoint::XXLarge, UiBreakpoint::XXLarge},
        {1024, 600, 1.0, UiBreakpoint::Large, UiBreakpoint::Large},
        {800, 480, 1.0, UiBreakpoint::Medium, UiBreakpoint::Medium},
        // A portrait phone: both ladders follow the scale.
        {1080, 2400, 1.8, UiBreakpoint::Large, UiBreakpoint::XXLarge},
    };
    for (const auto& c : cases) {
        INFO(c.w << "x" << c.h << " at " << c.scale);
        DisplayMetrics::set_active_scale(c.scale);
        lv_display_t* d = lv_display_create(c.w, c.h);
        CHECK(breakpoint_for(responsive_dimension(d)) == c.cramped);
        CHECK(breakpoint_for(responsive_vertical_dimension(d)) == c.vertical);
        lv_display_delete(d);
    }
    DisplayMetrics::set_active_scale(1.0);
}

TEST_CASE_METHOD(LVGLTestFixture, "A scaled UI steps every font token up, whatever it is named",
                 "[ui_scale][theme]") {
    std::string icon_size_unscaled;
    {
        ScopedScaledDisplay unscaled(1280, 800, 1.0);
        REQUIRE(global_const("cal_font_title") == "noto_sans_bold_32");
        REQUIRE(global_const("font_heading") == "noto_sans_32");
        icon_size_unscaled = global_const("icon_size");
    }
    ScopedScaledDisplay scaled(1920, 1200, 1.5);
    // The XLarge faces, one and a half times larger: a component's own font
    // token scales exactly as the global font_* tokens do.
    CHECK(global_const("cal_font_title") == "noto_sans_bold_48");
    CHECK(global_const("font_heading") == "noto_sans_48");
    // String tokens that are not faces are left alone.
    CHECK(global_const("icon_size") == icon_size_unscaled);
}

TEST_CASE_METHOD(LVGLTestFixture, "A face named in code scales like a font token",
                 "[ui_scale][theme]") {
    const lv_font_t* fallback = lv_font_get_default();
    {
        // The faces a 2x UI registers at startup: every tier, as the app does.
        ScopedScale doubled(2.0);
        AssetManager::register_fonts();
    }
    {
        ScopedScale unscaled(1.0);
        CHECK(helix::theme_scaled_face("mdi_icons_24") == &mdi_icons_24);
    }
    {
        ScopedScale doubled(2.0);
        CHECK(helix::theme_scaled_face("mdi_icons_24") == &mdi_icons_48);
        CHECK(helix::theme_scaled_face("noto_sans_14") == &noto_sans_28);
        // The render layer answers the same way through its installed source.
        CHECK(helix::render_theme::font("noto_sans_14", fallback) == &noto_sans_28);
        // A face nobody registered gives the caller's fallback.
        CHECK(helix::theme_scaled_face("no_such_face_24", fallback) == fallback);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "A component's own px consts scale with the UI",
                 "[ui_scale][theme]") {
    helix::install_xml_px_scale();
    std::optional<ScopedScale> scale(1.5);
    REQUIRE(lv_xml_register_component_from_data("ui_scale_probe", R"(
        <component>
          <consts>
            <px name="probe_w" value="240"/>
            <px name="probe_pull" value="-10"/>
            <px name="probe_zero" value="0"/>
            <px name="probe_badge_opa" value="200"/>
            <px name="probe_backdrop_opacity" value="120"/>
            <px name="probe_pct" value="50%"/>
            <int name="probe_count" value="4"/>
          </consts>
          <view extends="lv_obj"/>
        </component>)") == LV_RESULT_OK);
    scale.reset();

    lv_xml_component_scope_t* scope = lv_xml_component_get_scope("ui_scale_probe");
    REQUIRE(scope != nullptr);
    auto value = [scope](const char* name) {
        const char* v = lv_xml_get_const(scope, name);
        REQUIRE(v != nullptr);
        return std::string(v);
    };
    CHECK(value("probe_w") == "360");
    CHECK(value("probe_pull") == "-15");
    CHECK(value("probe_zero") == "0");
    // Opacities, percentages and non-px consts are not lengths.
    CHECK(value("probe_badge_opa") == "200");
    CHECK(value("probe_backdrop_opacity") == "120");
    CHECK(value("probe_pct") == "50%");
    CHECK(value("probe_count") == "4");

    lv_xml_component_unregister("ui_scale_probe");
}

TEST_CASE("Print-select cards keep their designed width under a UI scale",
          "[ui_scale][print_select][layout]") {
    // 1600px of cards at 150% is 1067px of layout: six cards, as a 1280x800
    // screen shows, not the nine narrow ones its pixels would hold.
    CHECK(choose_card_columns(1600, 16, 1.5) == 6);
    CHECK(choose_card_columns(1600, 16, 1.0) == 9);
    CHECK(choose_card_columns(1067, 11, 1.0) == 6);
    // Two 182px cards are too narrow for the scaled card, and one 380px card too wide.
    CHECK(choose_card_columns(380, 16, 1.5) == 0);
    CHECK(choose_card_columns(380, 16, 1.0) == 2);
}

TEST_CASE("The engine's length table names lengths by attribute, not by value", "[ui_scale][xml]") {
    for (const char* name : {"width", "style_pad_all-pressed", "style_shadow_offset_y"}) {
        INFO(name);
        CHECK(lv_xml_attr_is_length(name));
    }
    for (const char* name : {"style_bg_opa", "radius", "style_"}) {
        INFO(name);
        CHECK_FALSE(lv_xml_attr_is_length(name));
    }
    // A <style> element writes the property without the prefix.
    CHECK(lv_xml_style_prop_is_length("pad_all"));
    CHECK(lv_xml_style_prop_is_length("radius"));
    CHECK_FALSE(lv_xml_style_prop_is_length("bg_opa"));
    CHECK_FALSE(lv_xml_style_prop_is_length("flex_grow"));
}

TEST_CASE("A literal length scales only when it is a plain number", "[ui_scale][xml]") {
    helix::install_xml_px_scale();
    char buf[16];
    auto scaled = [&buf](const char* value) {
        return std::string(lv_xml_scale_px_literal(value, buf, sizeof(buf)));
    };
    std::optional<ScopedScale> scale(1.5);
    CHECK(scaled("240") == "360");
    CHECK(scaled("-10") == "-15");
    CHECK(scaled("1") == "2");
    // Left as written: zero, sentinels, and anything that is not a bare number.
    for (const char* kept :
         {"0", "9999", "32767", "50%", "content", "#space_lg", "$size", "12px", "-", ""}) {
        INFO(kept);
        CHECK(scaled(kept) == kept);
    }
    scale.reset();
    CHECK(scaled("240") == "240");
}

TEST_CASE_METHOD(LVGLTestFixture, "A parsed view grows every literal length exactly once",
                 "[ui_scale][xml]") {
    helix::install_xml_px_scale();
    std::optional<ScopedScale> scale(1.5);
    // The child takes a size as a prop, with a literal default.
    REQUIRE(lv_xml_register_component_from_data("ui_scale_child", R"(
        <component>
          <api>
            <prop name="side" type="string" default="24"/>
          </api>
          <view extends="lv_obj" width="$side" height="$side"/>
        </component>)") == LV_RESULT_OK);
    REQUIRE(lv_xml_register_component_from_data("ui_scale_parent", R"(
        <component>
          <consts>
            <px name="probe_pad" value="20"/>
          </consts>
          <styles>
            <style name="probe_style" pad_left="10" bg_opa="100" radius="9999"/>
          </styles>
          <view extends="lv_obj" width="400" height="300">
            <lv_obj name="literal" width="240" height="50%" style_pad_right="12"
                    style_pad_top="#probe_pad" style_bg_opa="200" style_border_width="1">
              <style name="probe_style"/>
            </lv_obj>
            <ui_scale_child name="defaulted"/>
            <ui_scale_child name="from_const" side="#probe_pad"/>
            <ui_scale_child name="written" side="40"/>
          </view>
        </component>)") == LV_RESULT_OK);
    auto* root =
        static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "ui_scale_parent", nullptr));
    scale.reset();
    REQUIRE(root != nullptr);
    lv_obj_update_layout(root);

    lv_obj_t* literal = lv_obj_find_by_name(root, "literal");
    REQUIRE(literal != nullptr);
    CHECK(lv_obj_get_width(literal) == 360);
    CHECK(lv_obj_get_style_pad_right(literal, LV_PART_MAIN) == 18);
    // A const was scaled where it registered, and is not scaled again.
    CHECK(lv_obj_get_style_pad_top(literal, LV_PART_MAIN) == 30);
    CHECK(lv_obj_get_style_border_width(literal, LV_PART_MAIN) == 2);
    CHECK(lv_obj_get_style_bg_opa(literal, LV_PART_MAIN) == 200);
    // A <style> element's literals: the length grows, the opacity and the pill
    // radius sentinel do not.
    CHECK(lv_obj_get_style_pad_left(literal, LV_PART_MAIN) == 15);
    CHECK(lv_obj_get_style_radius(literal, LV_PART_MAIN) == 9999);

    lv_obj_t* defaulted = lv_obj_find_by_name(root, "defaulted");
    lv_obj_t* from_const = lv_obj_find_by_name(root, "from_const");
    lv_obj_t* written = lv_obj_find_by_name(root, "written");
    REQUIRE(defaulted != nullptr);
    REQUIRE(from_const != nullptr);
    REQUIRE(written != nullptr);
    CHECK(lv_obj_get_width(defaulted) == 36);
    CHECK(lv_obj_get_width(from_const) == 30);
    // A number the instance writes into a prop the component uses as a length
    // scales once, as its default does.
    CHECK(lv_obj_get_width(written) == 60);
    CHECK(lv_obj_get_height(written) == 60);

    lv_obj_delete(root);
    lv_xml_component_unregister("ui_scale_parent");
    lv_xml_component_unregister("ui_scale_child");
}

TEST_CASE_METHOD(XMLTestFixture, "Nav strip, switch and corner radius grow with the UI scale",
                 "[ui_scale][theme][ui_switch]") {
    constexpr int kRounded = 4; // BorderRadiusSizes "Rounded"
    constexpr int kFull = helix::BorderRadiusSizes::kSizeCount - 1;
    // Nav width, switch width and height, surface and button radius.
    auto measure = [&] {
        std::vector<int> px;
        px.push_back(std::stoi(global_const("nav_width")));
        lv_obj_t* sw = ui_switch_create_themed(test_screen(), "medium");
        REQUIRE(sw != nullptr);
        px.push_back(lv_obj_get_style_width(sw, LV_PART_MAIN));
        px.push_back(lv_obj_get_style_height(sw, LV_PART_MAIN));
        lv_obj_delete(sw);
        px.push_back(helix::theme_border_radius_px(nullptr, kRounded));
        px.push_back(helix::theme_button_radius_px(nullptr, kRounded));
        return px;
    };
    std::vector<int> unscaled;
    {
        ScopedScaledDisplay plain(1280, 800, 1.0);
        unscaled = measure();
    }
    ScopedScaledDisplay scaled(1920, 1200, 1.5);
    const std::vector<int> grown = measure();
    for (size_t i = 0; i < grown.size(); i++) {
        CAPTURE(i);
        CHECK(grown[i] == DisplayMetrics::scaled_px(unscaled[i], 1.5));
    }
    // "Full" is a pill sentinel, not a length.
    CHECK(helix::theme_button_radius_px(nullptr, kFull) == 9999);
}
