// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A theme's button_style: how accent buttons are filled and lettered, the
// readable-accent rule behind their labels, and the dialog confirm that stays solid.

#include "ui_button.h"

#include "../lvgl_ui_test_fixture.h"
#include "../ui_test_utils.h"
#include "core/update_queue.h"
#include "theme_loader.h"
#include "theme_manager.h"

#include <filesystem>

#include "../catch_amalgamated.hpp"

namespace {

uint32_t rgb(lv_color_t c) {
    return lv_color_to_u32(c) & 0xFFFFFF;
}

/// Shows the active palette under @p style for the life of the guard.
class ScopedButtonStyle {
  public:
    explicit ScopedButtonStyle(helix::ButtonStyle style) {
        ThemePalette p = ThemeManager::instance().current_palette();
        p.button_style = style;
        ThemeManager::instance().preview_palette(p);
    }
    ~ScopedButtonStyle() {
        ThemeManager::instance().cancel_preview();
    }
    ScopedButtonStyle(const ScopedButtonStyle&) = delete;
    ScopedButtonStyle& operator=(const ScopedButtonStyle&) = delete;
};

ThemePalette palette_of(const helix::ModePalette& mp, bool dark, helix::ButtonStyle style) {
    auto c = [](const std::string& hex) { return theme_manager_parse_hex_color(hex.c_str()); };
    ThemePalette p;
    p.screen_bg = c(mp.screen_bg);
    p.overlay_bg = c(mp.overlay_bg);
    p.card_bg = c(mp.card_bg);
    p.elevated_bg = c(mp.elevated_bg);
    p.border = c(mp.border);
    p.text = c(mp.text);
    p.text_muted = c(mp.text_muted);
    p.text_subtle = c(mp.text_subtle);
    p.primary = c(mp.primary);
    p.secondary = c(mp.secondary);
    p.tertiary = c(mp.tertiary);
    p.info = c(mp.info);
    p.success = c(mp.success);
    p.warning = c(mp.warning);
    p.danger = c(mp.danger);
    p.focus = c(mp.focus);
    p.dark = dark;
    p.button_style = style;
    return p;
}

} // namespace

// button_look across the shipped themes

// Every shipped theme, every mode it has, every non-solid style: an accent
// button's label reads at 4.5:1 on its fill (the card behind an outline).
TEST_CASE("every shipped theme letters its accent buttons at 4.5:1 in every button style",
          "[theme][button_style]") {
    const auto dir = std::filesystem::path(helix::get_default_themes_directory());
    REQUIRE(std::filesystem::is_directory(dir));
    int checked = 0;
    for (const auto& file : std::filesystem::directory_iterator(dir)) {
        if (file.path().extension() != ".json") {
            continue;
        }
        const helix::ThemeData theme = helix::load_theme_from_file(file.path().string());
        for (const bool dark : {true, false}) {
            const helix::ModePalette& mp = dark ? theme.dark : theme.light;
            if (!mp.is_valid()) {
                continue;
            }
            for (const auto style : {helix::ButtonStyle::Tonal, helix::ButtonStyle::Tinted,
                                     helix::ButtonStyle::Outline}) {
                const ThemePalette p = palette_of(mp, dark, style);
                for (const lv_color_t accent :
                     {p.primary, p.tertiary, p.danger, p.success, p.warning}) {
                    const helix::ButtonLook look = helix::button_look(p, accent, false);
                    REQUIRE(look.text.has_value());
                    const lv_color_t behind =
                        look.fill_opa == LV_OPA_TRANSP ? p.card_bg : look.fill;
                    CAPTURE(file.path().filename().string(), dark, static_cast<int>(style),
                            rgb(accent), rgb(*look.text), rgb(behind));
                    CHECK(wcag::contrast(*look.text, behind) >= 4.5);
                    ++checked;
                }
            }
        }
    }
    CHECK(checked > 0);
}

// ui_button and the dialog confirm

TEST_CASE_METHOD(LVGLUITestFixture, "the navbar e-stop stays solid danger in every button style",
                 "[ui_button][button_style][estop]") {
    for (const auto style :
         {helix::ButtonStyle::Tonal, helix::ButtonStyle::Tinted, helix::ButtonStyle::Outline}) {
        ScopedButtonStyle scoped(style);
        auto* estop = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "navbar_estop", nullptr));
        REQUIRE(estop != nullptr);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        INFO(helix::button_style_keyword(style));
        CHECK(rgb(lv_obj_get_style_bg_color(estop, LV_PART_MAIN)) ==
              rgb(theme_manager_get_color("danger")));
        CHECK(lv_obj_get_style_bg_opa(estop, LV_PART_MAIN) == LV_OPA_COVER);
        lv_obj_delete(estop);
    }
}
