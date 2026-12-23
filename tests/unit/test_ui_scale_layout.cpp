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

#include "ui_panel_print_select.h"
#include "ui_switch.h"

#include "../test_fixtures.h"
#include "border_radius_sizes.h"
#include "display_metrics.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "helix-xml/src/xml/lv_xml_px_scale.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::choose_card_columns;
using helix::DisplayMetrics;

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

std::string global_const(const char* name) {
    const char* v = lv_xml_get_const(nullptr, name);
    REQUIRE(v != nullptr);
    return v;
}

} // namespace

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
