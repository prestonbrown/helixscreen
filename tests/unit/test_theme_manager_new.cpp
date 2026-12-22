// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "theme_loader.h"
#include "theme_manager.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(LVGLTestFixture, "InputBg style is an unfilled field with a text_subtle outline",
                 "[theme-manager][input-style]") {
    auto& tm = ThemeManager::instance();
    tm.init();

    lv_style_t* input = tm.get_style(StyleRole::InputBg);
    REQUIRE(input != nullptr);

    lv_style_value_t v;
    REQUIRE(lv_style_get_prop(input, LV_STYLE_BG_OPA, &v) == LV_STYLE_RES_FOUND);
    CHECK(v.num == LV_OPA_0);

    const auto& pal = tm.current_palette();
    REQUIRE(lv_style_get_prop(input, LV_STYLE_BORDER_COLOR, &v) == LV_STYLE_RES_FOUND);
    CHECK(lv_color_eq(v.color,
                      helix::field_outline_color(pal.text_subtle, pal.screen_bg, pal.overlay_bg,
                                                 pal.card_bg, pal.elevated_bg)));

    REQUIRE(lv_style_get_prop(input, LV_STYLE_BORDER_WIDTH, &v) == LV_STYLE_RES_FOUND);
    CHECK(v.num > 0);
}

TEST_CASE("field_outline_color keeps text_subtle when it already clears every surface",
          "[theme-manager][input-style]") {
    lv_color_t subtle = lv_color_hex(0x9A9AA4);
    lv_color_t bg = lv_color_hex(0x101012);
    REQUIRE(helix::contrast_ratio(subtle, bg) >= helix::kFieldOutlineContrastThreshold);
    CHECK(lv_color_eq(helix::field_outline_color(subtle, bg, bg, bg, bg), subtle));
}

TEST_CASE_METHOD(LVGLTestFixture, "Themed dropdown is an unfilled field with an opaque popup list",
                 "[theme-manager][input-style]") {
    // Attaches the theme to the display, so widgets created below get its apply callback.
    theme_manager_init(lv_display_get_default(), theme_manager_is_dark_mode());
    lv_obj_t* dd = lv_dropdown_create(lv_screen_active());
    lv_obj_t* list = lv_dropdown_get_list(dd);
    REQUIRE(list != nullptr);

    REQUIRE(lv_obj_get_style_bg_opa(dd, LV_PART_MAIN) == LV_OPA_TRANSP);
    CHECK(lv_obj_get_style_bg_opa(list, LV_PART_MAIN) == LV_OPA_COVER);

    lv_obj_delete(dd);
}

TEST_CASE_METHOD(LVGLTestFixture, "Switch knob is neutral when off and accented when on",
                 "[theme-manager][switch-style]") {
    const bool original_dark = theme_manager_is_dark_mode();
    for (bool dark : {true, false}) {
        INFO((dark ? "dark" : "light") << " mode");
        theme_manager_init(lv_display_get_default(), dark);
        lv_obj_t* sw = lv_switch_create(lv_screen_active());
        const auto& pal = ThemeManager::instance().current_palette();

        lv_obj_remove_state(sw, LV_STATE_CHECKED);
        lv_color_t off = lv_obj_get_style_bg_color(sw, LV_PART_KNOB);
        int32_t off_border = lv_obj_get_style_border_width(sw, LV_PART_KNOB);
        lv_obj_add_state(sw, LV_STATE_CHECKED);
        lv_color_t on = lv_obj_get_style_bg_color(sw, LV_PART_KNOB);

        // Dark: muted gray knob. Light: a card-colored knob, outlined so it reads on the track.
        CHECK(lv_color_eq(off, dark ? pal.text_muted : pal.card_bg));
        CHECK(off_border == (dark ? 0 : 1));
        CHECK_FALSE(lv_color_eq(off, on));

        lv_obj_delete(sw);
    }
    theme_manager_init(lv_display_get_default(), original_dark);
}

TEST_CASE_METHOD(LVGLTestFixture, "All registered configure functions are called",
                 "[theme-manager][configure-all]") {
    auto& tm = ThemeManager::instance();
    tm.init();

    // Check that all major style roles have properties set
    struct TestCase {
        StyleRole role;
        lv_style_prop_t prop;
    };

    TestCase cases[] = {
        {StyleRole::Card, LV_STYLE_BG_COLOR},
        {StyleRole::Dialog, LV_STYLE_BG_COLOR},
        {StyleRole::TextPrimary, LV_STYLE_TEXT_COLOR},
        {StyleRole::IconPrimary, LV_STYLE_TEXT_COLOR},
        {StyleRole::Button, LV_STYLE_BG_COLOR},
        {StyleRole::ButtonPrimary, LV_STYLE_BG_COLOR},
        {StyleRole::SeverityInfo, LV_STYLE_BORDER_COLOR},
        {StyleRole::Dropdown, LV_STYLE_BG_COLOR},
        {StyleRole::Checkbox, LV_STYLE_BG_COLOR},
        {StyleRole::Switch, LV_STYLE_BG_COLOR},
        {StyleRole::Slider, LV_STYLE_BG_COLOR},
        {StyleRole::Spinner, LV_STYLE_ARC_COLOR},
        {StyleRole::Arc, LV_STYLE_ARC_COLOR},
    };

    for (const auto& tc : cases) {
        lv_style_t* style = tm.get_style(tc.role);
        REQUIRE(style != nullptr);

        lv_style_value_t val;
        INFO("Testing StyleRole index " << static_cast<int>(tc.role));
        REQUIRE(lv_style_get_prop(style, tc.prop, &val) == LV_STYLE_RES_FOUND);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "A light palette with pure black text keeps its own colors",
                 "[theme-manager][palette]") {
    auto& tm = ThemeManager::instance();
    tm.init();
    struct SavedPalettes {
        ThemePalette light;
        ThemePalette dark;
        ~SavedPalettes() {
            ThemeManager::instance().set_palettes(light, dark);
        }
    } saved{tm.light_palette(), tm.dark_palette()};

    ThemePalette light = tm.light_palette();
    light.text = lv_color_hex(0x000000);
    light.screen_bg = lv_color_hex(0xF2F2F7);
    light.primary = lv_color_hex(0x007AFF);
    light.danger = lv_color_hex(0xFF3B30);
    tm.shutdown();
    tm.set_palettes(light, tm.dark_palette());
    tm.init();
    tm.set_dark_mode(false);

    CHECK(lv_color_to_u32(tm.get_color("danger")) == lv_color_to_u32(lv_color_hex(0xFF3B30)));
    CHECK(lv_color_to_u32(tm.get_color("primary")) == lv_color_to_u32(lv_color_hex(0x007AFF)));
    CHECK(lv_color_to_u32(tm.get_color("text")) == lv_color_to_u32(lv_color_hex(0x000000)));
}

TEST_CASE_METHOD(LVGLTestFixture, "get_color returns palette colors",
                 "[theme-manager][get-color]") {
    auto& tm = ThemeManager::instance();
    tm.init();

    lv_color_t primary = tm.get_color("primary");
    lv_color_t danger = tm.get_color("danger");

    // Should return actual colors (not default black or magenta error)
    REQUIRE((primary.red + primary.green + primary.blue) > 0);
    REQUIRE(danger.red > 0); // Danger should have red component

    // Unknown returns magenta
    lv_color_t unknown = tm.get_color("nonexistent");
    REQUIRE(unknown.red == 0xFF);
    REQUIRE(unknown.green == 0x00);
    REQUIRE(unknown.blue == 0xFF);
}

TEST_CASE_METHOD(LVGLTestFixture, "preview_palette applies temporarily",
                 "[theme-manager][preview]") {
    auto& tm = ThemeManager::instance();
    tm.init();

    lv_style_t* card = tm.get_style(StyleRole::Card);
    lv_style_value_t original_bg;
    lv_style_get_prop(card, LV_STYLE_BG_COLOR, &original_bg);

    // Preview a different palette
    ThemePalette preview_palette = tm.current_palette();
    preview_palette.card_bg = lv_color_hex(0xFF0000); // Red

    tm.preview_palette(preview_palette);
    REQUIRE(tm.is_previewing() == true);

    lv_style_value_t preview_bg;
    lv_style_get_prop(card, LV_STYLE_BG_COLOR, &preview_bg);
    REQUIRE(preview_bg.color.red == 0xFF);

    // Cancel reverts
    tm.cancel_preview();
    REQUIRE(tm.is_previewing() == false);

    lv_style_value_t reverted_bg;
    lv_style_get_prop(card, LV_STYLE_BG_COLOR, &reverted_bg);
    REQUIRE(reverted_bg.color.red == original_bg.color.red);
}

// theme_manager_get_contrast_adjusted_text: the palette's own text color,
// shifted toward its pole only as far as 4:1 requires

// helixscreen dark: the Controls Motion button's #E8E8EC label on the #3A7CC8
// primary measures ~3.5:1. The shift must stay light and keep the theme's
// tint instead of flipping to black.
TEST_CASE("contrast_adjusted_text keeps the dark-theme label light on primary #3A7CC8",
          "[theme][contrast][1648]") {
    lv_color_t text = lv_color_hex(0xE8E8EC);
    lv_color_t fill = lv_color_hex(0x3A7CC8);
    REQUIRE(wcag::contrast(text, fill) < 4.0);
    lv_color_t result = theme_manager_get_contrast_adjusted_text(text, fill);
    CAPTURE(lv_color_to_u32(result) & 0xFFFFFF, wcag::contrast(result, fill));
    CHECK(wcag::contrast(result, fill) >= 4.0);
    CHECK(wcag::luminance(result) > wcag::luminance(fill));
    // Pure white is not required to reach 4:1 here, so the tint must survive.
    CHECK((lv_color_to_u32(result) & 0xFFFFFF) != 0xFFFFFF);
    CHECK((lv_color_to_u32(result) & 0xFFFFFF) != 0x000000);
}

// Mirror on the dark side: mid-gray text on a light gray fill darkens toward
// black just enough, without snapping to pure black.
TEST_CASE("contrast_adjusted_text darkens failing dark text without snapping to black",
          "[theme][contrast][1648]") {
    lv_color_t text = lv_color_hex(0x666666);
    lv_color_t fill = lv_color_hex(0xB0B0B0);
    REQUIRE(wcag::contrast(text, fill) < 4.0);
    lv_color_t result = theme_manager_get_contrast_adjusted_text(text, fill);
    CAPTURE(lv_color_to_u32(result) & 0xFFFFFF, wcag::contrast(result, fill));
    CHECK(wcag::contrast(result, fill) >= 4.0);
    CHECK(wcag::luminance(result) < wcag::luminance(fill));
    CHECK((lv_color_to_u32(result) & 0xFFFFFF) != 0x000000);
}

// When no tint on the text's own side can reach 4:1 (light text on a light
// fill), the function falls back to the pure-pole picker, which can.
TEST_CASE(
    "contrast_adjusted_text falls back to the readable pole when its own side cannot reach 4:1",
    "[theme][contrast][1648]") {
    lv_color_t text = lv_color_hex(0xFFFFFF);
    lv_color_t fill = lv_color_hex(0xB0B0B0);
    REQUIRE(wcag::contrast(text, fill) < 4.0); // white is the best light-side try
    lv_color_t result = theme_manager_get_contrast_adjusted_text(text, fill);
    CHECK(lv_color_eq(result, theme_manager_get_readable_on(fill)));
}

// Every shipped theme, in every mode it supports:
// - the field outline clears 3:1 on every surface
// - the foreground picked for an accent fill clears WCAG AA, which the palette's
//   own text color often does not
// - that text color, adjusted for the fill, clears 4:1 and is left byte for byte
//   alone where it already does
// theme_manager_get_contrast_color() gives light text on dark, dark on light.
TEST_CASE_METHOD(LVGLTestFixture, "every shipped theme keeps outlines and accent labels readable",
                 "[theme][contrast][1648][input-style]") {
    auto c = [](const std::string& hex) { return theme_manager_parse_hex_color(hex.c_str()); };
    int combinations = 0;
    for (const auto& entry :
         std::filesystem::directory_iterator(helix::get_default_themes_directory())) {
        if (entry.path().extension() != ".json")
            continue;
        const std::string filename = entry.path().filename().string();
        std::ifstream in(entry.path());
        std::stringstream buf;
        buf << in.rdbuf();
        helix::ThemeData theme = helix::parse_theme_json(buf.str(), filename);
        CAPTURE(filename);
        REQUIRE(theme.is_valid());

        for (const bool dark : {true, false}) {
            if (dark ? !theme.supports_dark() : !theme.supports_light())
                continue;
            CAPTURE(dark);
            const helix::ModePalette& mp = dark ? theme.dark : theme.light;
            const lv_color_t outline =
                helix::field_outline_color(c(mp.text_subtle), c(mp.screen_bg), c(mp.overlay_bg),
                                           c(mp.card_bg), c(mp.elevated_bg));
            for (const std::string* surface :
                 {&mp.screen_bg, &mp.overlay_bg, &mp.card_bg, &mp.elevated_bg}) {
                CAPTURE(*surface);
                CHECK(helix::contrast_ratio(outline, c(*surface)) >=
                      helix::kFieldOutlineContrastThreshold - 0.01);
            }
            const lv_color_t text = c(mp.text);
            for (const std::string* accent :
                 {&mp.primary, &mp.secondary, &mp.success, &mp.warning, &mp.danger}) {
                const lv_color_t fill = c(*accent);
                const lv_color_t adjusted = theme_manager_get_contrast_adjusted_text(text, fill);
                CAPTURE(*accent, mp.text, lv_color_to_u32(adjusted) & 0xFFFFFF);
                CHECK(wcag::contrast(theme_manager_get_readable_on(fill), fill) >= 4.5);
                CHECK(wcag::contrast(adjusted, fill) >= 4.0);
                if (wcag::contrast(text, fill) >= 4.0)
                    CHECK(lv_color_eq(adjusted, text));
                ++combinations;
            }
        }
    }
    // A wrong directory would pass vacuously; the shipped set is 18 themes.
    REQUIRE(combinations >= 18 * 5);

    ThemeManager::instance().init();
    CHECK(theme_compute_brightness(theme_manager_get_contrast_color(lv_color_hex(0x2E3440))) > 128);
    CHECK(theme_compute_brightness(theme_manager_get_contrast_color(lv_color_hex(0xECEFF4))) < 128);
}

// The translucent overload judges contrast against the fill as it renders,
// composited over its backing: against the raw fill an edit-mode icon measures
// as low as 1.3:1.
TEST_CASE("contrast_adjusted_text reads on a translucent pill as it lands on screen",
          "[theme][contrast][edit-chrome]") {
    struct Row {
        const char* name;
        uint32_t text, fill, backing;
        lv_opa_t opa;
        double ratio;
    };
    // The chrome pill is the text color at half opacity and overhangs the widget,
    // so card and screen both back it. The delete-page pill holds the helper's
    // own 4:1.
    const Row rows[] = {
        {"chrome dark/card", 0xE8E8EC, 0xE8E8EC, 0x202023, LV_OPA_50, 4.5},
        {"chrome dark/screen", 0xE8E8EC, 0xE8E8EC, 0x19191C, LV_OPA_50, 4.5},
        {"chrome light/card", 0x2A2A2E, 0x2A2A2E, 0xFFFFFF, LV_OPA_50, 4.5},
        {"chrome light/screen", 0x2A2A2E, 0x2A2A2E, 0xF0F0F4, LV_OPA_50, 4.5},
        {"delete-page dark", 0xFFFFFF, 0xD94848, 0x19191C, LV_OPA_80, 4.0},
        {"delete-page light", 0xFFFFFF, 0xC43030, 0xF0F0F4, LV_OPA_80, 4.0},
    };
    for (const Row& row : rows) {
        const lv_color_t fill = lv_color_hex(row.fill);
        const lv_color_t backing = lv_color_hex(row.backing);
        const lv_color_t composited = lv_color_mix(fill, backing, row.opa);
        const lv_color_t icon = theme_manager_get_contrast_adjusted_text(
            lv_color_hex(row.text), fill, backing, row.opa, row.ratio);
        CAPTURE(row.name, lv_color_to_u32(icon) & 0xFFFFFF, lv_color_to_u32(composited) & 0xFFFFFF,
                wcag::contrast(icon, composited));
        CHECK(wcag::contrast(icon, composited) >= row.ratio);
    }
}

// responsive_dimension: the cramped axis keys the breakpoint ladder

namespace {

/// A bufferless display of the given size, deleted with the scope.
class ScopedDisplay {
  public:
    ScopedDisplay(int32_t w, int32_t h) : display_(lv_display_create(w, h)) {}
    ~ScopedDisplay() {
        if (display_) {
            lv_display_delete(display_);
        }
    }
    ScopedDisplay(const ScopedDisplay&) = delete;
    ScopedDisplay& operator=(const ScopedDisplay&) = delete;

    lv_display_t* get() const {
        return display_;
    }

  private:
    lv_display_t* display_;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "responsive_dimension picks the smaller screen axis",
                 "[theme][breakpoints]") {
    const struct {
        int32_t w, h, want;
    } cases[] = {
        {800, 480, 480}, {1024, 600, 600}, {480, 800, 480},
        {320, 480, 320}, {272, 480, 272},  {480, 480, 480},
    };
    for (const auto& c : cases) {
        CAPTURE(c.w, c.h);
        ScopedDisplay display(c.w, c.h);
        REQUIRE(display.get() != nullptr);
        CHECK(responsive_dimension(display.get()) == c.want);
    }

    // No display named: the default one, which is the fixture's own.
    CHECK(responsive_dimension(nullptr) == std::min(kTestDisplayWidth, kTestDisplayHeight));
}
