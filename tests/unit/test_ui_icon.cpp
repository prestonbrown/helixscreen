// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_icon.cpp
 * @brief The icon widget: codepoint lookup, variant colors, contrast.
 */

#include "ui_fonts.h"

#include "../../include/ui_icon.h"
#include "../../include/ui_icon_codepoints.h"
#include "../lvgl_test_fixture.h"
#include "theme_manager.h"

#include <cstring>
#include <string>

#include "../catch_amalgamated.hpp"

// Icon Codepoint Lookup

TEST_CASE("Icon codepoint lookup returns nullptr for unknown icons", "[ui_icon][codepoint]") {
    const char* unknown = helix::ui::icon::lookup_codepoint("nonexistent_icon_xyz");
    REQUIRE(unknown == nullptr);
}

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

// Helper: Create a dark mode test palette with distinct colors
static ThemePalette make_dark_test_palette() {
    ThemePalette p = {};
    p.screen_bg = lv_color_hex(0x121212);
    p.overlay_bg = lv_color_hex(0x1A1A1A);
    p.card_bg = lv_color_hex(0x1E1E1E);
    p.elevated_bg = lv_color_hex(0x2D2D2D);
    p.border = lv_color_hex(0x424242);
    p.text = lv_color_hex(0xE0E0E0);
    p.text_muted = lv_color_hex(0xA0A0A0);
    p.text_subtle = lv_color_hex(0x808080);
    p.primary = lv_color_hex(0x2196F3);
    p.secondary = lv_color_hex(0x03DAC6);
    p.tertiary = lv_color_hex(0x6C757D);
    p.info = lv_color_hex(0x42A5F5);
    p.success = lv_color_hex(0x4CAF50);
    p.warning = lv_color_hex(0xFFA726);
    p.danger = lv_color_hex(0xEF5350);
    p.focus = lv_color_hex(0x4FC3F7);
    return p;
}

// Semantic variant names

TEST_CASE_METHOD(LVGLUITestFixture, "ui_icon: each variant name takes its theme role's color",
                 "[reactive-icon][variant-names][semantic][api]") {
    const struct {
        const char* variant;
        StyleRole role;
    } rows[] = {
        {"text", StyleRole::IconText},       {"muted", StyleRole::TextMuted},
        {"primary", StyleRole::IconPrimary}, {"secondary", StyleRole::IconSecondary},
        {"danger", StyleRole::IconDanger},   {"success", StyleRole::IconSuccess},
        {"warning", StyleRole::IconWarning}, {"none", StyleRole::IconText},
    };
    for (const auto& row : rows) {
        CAPTURE(row.variant);
        lv_style_t* style = ThemeManager::instance().get_style(row.role);
        REQUIRE(style != nullptr);
        lv_style_value_t value;
        REQUIRE(lv_style_get_prop(style, LV_STYLE_TEXT_COLOR, &value) == LV_STYLE_RES_FOUND);

        // Declared in XML, and set on a plain icon afterwards.
        const char* declared[] = {"src", "home", "variant", row.variant, nullptr};
        const char* plain[] = {"src", "home", nullptr};
        for (const bool by_api : {false, true}) {
            CAPTURE(by_api);
            lv_obj_t* icon = static_cast<lv_obj_t*>(
                lv_xml_create(test_screen(), "icon", by_api ? plain : declared));
            REQUIRE(icon != nullptr);
            if (by_api) {
                helix::ui::icon::set_variant(icon, row.variant);
            }
            CHECK(lv_color_eq(lv_obj_get_style_text_color(icon, LV_PART_MAIN), value.color));
            lv_obj_delete(icon);
        }
    }
}

// Reactive theme change: icons update when the theme changes

TEST_CASE_METHOD(LVGLUITestFixture, "ui_icon: style matches shared style after theme change",
                 "[reactive-icon][reactive]") {
    const char* attrs[] = {"src", "home", "variant", "text", nullptr};
    lv_obj_t* icon = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "icon", attrs));
    REQUIRE(icon != nullptr);

    lv_style_t* shared_style = ThemeManager::instance().get_style(StyleRole::IconText);
    REQUIRE(shared_style != nullptr);

    // Update to dark mode
    ThemePalette dark_palette = make_dark_test_palette();
    auto& tm = ThemeManager::instance();
    tm.set_palettes(dark_palette, dark_palette);
    tm.set_dark_mode(true);

    lv_obj_report_style_change(nullptr);

    lv_style_value_t style_value;
    lv_style_res_t res = lv_style_get_prop(shared_style, LV_STYLE_TEXT_COLOR, &style_value);
    REQUIRE(res == LV_STYLE_RES_FOUND);

    lv_color_t icon_color = lv_obj_get_style_text_color(icon, LV_PART_MAIN);

    uint32_t style_rgb = lv_color_to_u32(style_value.color) & 0x00FFFFFF;
    uint32_t icon_rgb = lv_color_to_u32(icon_color) & 0x00FFFFFF;
    INFO("Shared style text_color: 0x" << std::hex << style_rgb);
    INFO("Icon actual text_color: 0x" << std::hex << icon_rgb);

    // The icon should have the same color as the shared style after update
    // ui_icon applies the shared style through lv_obj_add_style()
    REQUIRE(lv_color_eq(icon_color, style_value.color));

    lv_obj_delete(icon);
}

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
