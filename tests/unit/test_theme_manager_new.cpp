// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "theme_loader.h"
#include "theme_manager.h"

#include <filesystem>
#include <fstream>
#include <sstream>

#include "../catch_amalgamated.hpp"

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

// theme_manager_get_contrast_adjusted_text: the palette's own text color,
// shifted toward its pole only as far as 4:1 requires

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
