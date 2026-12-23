// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_icon.cpp
 * @brief The icon widget: glyph lookup and contrast.
 */

#include "ui_fonts.h"

#include "../../include/ui_icon.h"
#include "../../include/ui_icon_codepoints.h"
#include "../lvgl_test_fixture.h"
#include "theme_manager.h"

#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

// The Spoolman logo is not an MDI glyph: it comes from helix-custom-icons.ttf,
// merged into the icon faces by regen_mdi_fonts.sh. A face regenerated without
// that font still compiles, and the icon then draws nothing at all.
TEST_CASE("Spoolman icon resolves to a custom glyph present in every icon face",
          "[ui_icon][codepoint]") {
    const char* utf8 = helix::ui::icon::lookup_codepoint("spoolman");
    REQUIRE(utf8 != nullptr);
    REQUIRE(std::strlen(utf8) == 4);
    const auto* b = reinterpret_cast<const unsigned char*>(utf8);
    const uint32_t cp =
        ((b[0] & 0x07u) << 18) | ((b[1] & 0x3Fu) << 12) | ((b[2] & 0x3Fu) << 6) | (b[3] & 0x3Fu);
    REQUIRE(cp == 0xFE000);

    const lv_font_t* faces[] = {&mdi_icons_14, &mdi_icons_16, &mdi_icons_24,
                                &mdi_icons_32, &mdi_icons_48, &mdi_icons_64,
                                &mdi_icons_80, &mdi_icons_96, &mdi_icons_128};
    for (const lv_font_t* face : faces) {
        lv_font_glyph_dsc_t dsc{};
        INFO("face line height " << face->line_height);
        REQUIRE(lv_font_get_glyph_dsc(face, &dsc, cp, 0));
        CHECK(dsc.box_w > 0);
        CHECK(dsc.box_h > 0);
    }
}

// Legacy Prefix Stripping

TEST_CASE("strip_legacy_prefix drops the old mat_ spelling", "[ui_icon][legacy]") {
    const struct {
        const char* name;
        const char* glyph;
    } rows[] = {
        {"mat_home", "home"},     {"mat_wifi_img", "wifi"},
        {"home_img", "home_img"}, // _img alone is not stripped
        {"wifi", "wifi"},         {"", ""},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        CHECK(std::string(helix::ui::icon::strip_legacy_prefix(row.name)) == row.glyph);
    }
    CHECK(helix::ui::icon::strip_legacy_prefix(nullptr) == nullptr);
}

// Reactive icon tests: icon widgets update their color when the theme changes.
// The implementation uses shared styles from ThemeManager which update in-place
// when the theme mode changes.

#include "../lvgl_ui_test_fixture.h"
#include "theme_manager.h"

// Reactive theme change: icons update when the theme changes

TEST_CASE_METHOD(LVGLUITestFixture, "a contrast icon reads against the nearest filled ancestor",
                 "[ui_icon]") {
    lv_obj_t* card = lv_obj_create(test_screen());
    lv_obj_t* clear = lv_obj_create(card);
    lv_obj_set_style_bg_opa(clear, LV_OPA_TRANSP, LV_PART_MAIN);
    lv_obj_t* glyph = lv_label_create(clear);
    const lv_color_t text = theme_manager_get_color("text");

    const lv_color_t dark = theme_manager_get_color("screen_bg");
    lv_obj_set_style_bg_color(card, dark, LV_PART_MAIN);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, LV_PART_MAIN);
    const lv_color_t on_dark = helix::ui::icon::contrast_color(glyph);
    CHECK(lv_color_eq(on_dark, theme_manager_get_contrast_adjusted_text(text, dark)));

    // The fill changes under the icon and the answer follows it.
    const lv_color_t light = theme_manager_get_color("text");
    lv_obj_set_style_bg_color(card, light, LV_PART_MAIN);
    const lv_color_t on_light = helix::ui::icon::contrast_color(glyph);
    CHECK(lv_color_eq(on_light, theme_manager_get_contrast_adjusted_text(text, light)));
    CHECK_FALSE(lv_color_eq(on_dark, on_light));
}
