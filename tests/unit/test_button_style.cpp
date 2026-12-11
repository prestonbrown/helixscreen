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

/// Red leads both other channels clearly: a red tint, not a grey or white.
bool is_reddish(lv_color_t c) {
    return c.red > c.green + 12 && c.red > c.blue + 12;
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

lv_obj_t* first_label(lv_obj_t* btn) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
        lv_obj_t* child = lv_obj_get_child(btn, static_cast<int32_t>(i));
        if (lv_obj_check_type(child, &lv_label_class)) {
            return child;
        }
    }
    return nullptr;
}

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

// ============================================================================
// readable_accent_text
// ============================================================================

TEST_CASE("readable_accent_text returns an accent that already reads unchanged",
          "[theme][button_style]") {
    const lv_color_t accent = lv_color_hex(0xFF8080);
    const lv_color_t fill = lv_color_hex(0x000000);
    REQUIRE(wcag::contrast(accent, fill) > 8.0);
    CHECK(rgb(helix::readable_accent_text(accent, fill, /*dark=*/true)) == 0xFF8080);
}

// helixscreen dark: danger #D94848 on elevated #34343A measures 2.93:1.
TEST_CASE("readable_accent_text lightens a dark-mode accent just to 4.5:1, keeping its hue",
          "[theme][button_style]") {
    const lv_color_t accent = lv_color_hex(0xD94848);
    const lv_color_t fill = lv_color_hex(0x34343A);
    REQUIRE(wcag::contrast(accent, fill) < 3.0);
    const lv_color_t out = helix::readable_accent_text(accent, fill, /*dark=*/true);
    CAPTURE(rgb(out), wcag::contrast(out, fill));
    CHECK(wcag::contrast(out, fill) >= 4.5);
    CHECK(wcag::contrast(out, fill) < 5.0); // the least shift, not white
    CHECK(wcag::luminance(out) > wcag::luminance(accent));
    CHECK(is_reddish(out));
}

// helixscreen light: danger #C43030 on elevated #D8D8E0 measures 3.89:1.
TEST_CASE("readable_accent_text darkens a light-mode accent just to 4.5:1, keeping its hue",
          "[theme][button_style]") {
    const lv_color_t accent = lv_color_hex(0xC43030);
    const lv_color_t fill = lv_color_hex(0xD8D8E0);
    REQUIRE(wcag::contrast(accent, fill) < 4.5);
    const lv_color_t out = helix::readable_accent_text(accent, fill, /*dark=*/false);
    CAPTURE(rgb(out), wcag::contrast(out, fill));
    CHECK(wcag::contrast(out, fill) >= 4.5);
    CHECK(wcag::contrast(out, fill) < 5.0);
    CHECK(wcag::luminance(out) < wcag::luminance(accent));
    CHECK(is_reddish(out));
}

// The mode decides the direction, not the accent's side of the fill: a dark
// accent on a dark fill in dark mode lightens and stays red, where darkening
// could never reach 4.5:1 and would leave only plain white.
TEST_CASE("readable_accent_text moves toward the mode's pole", "[theme][button_style]") {
    const lv_color_t accent = lv_color_hex(0x401010);
    const lv_color_t fill = lv_color_hex(0x303030);
    REQUIRE(wcag::luminance(accent) < wcag::luminance(fill));
    const lv_color_t out = helix::readable_accent_text(accent, fill, /*dark=*/true);
    CAPTURE(rgb(out));
    CHECK(wcag::luminance(out) > wcag::luminance(fill));
    CHECK(wcag::contrast(out, fill) >= 4.5);
    CHECK(is_reddish(out));
}

// ============================================================================
// button_look across the shipped themes
// ============================================================================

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

TEST_CASE("button_look draws each style's fill and border", "[theme][button_style]") {
    ThemePalette p;
    p.card_bg = lv_color_hex(0x222226);
    p.elevated_bg = lv_color_hex(0x34343A);
    p.text = lv_color_hex(0xE8E8EC);
    p.text_subtle = lv_color_hex(0x787882);
    p.dark = true;
    const lv_color_t red = lv_color_hex(0xD94848);

    SECTION("solid fills with the accent and leaves the label to the contrast pick") {
        p.button_style = helix::ButtonStyle::Solid;
        const auto look = helix::button_look(p, red, false);
        CHECK(rgb(look.fill) == 0xD94848);
        CHECK(look.fill_opa == LV_OPA_COVER);
        CHECK_FALSE(look.text.has_value());
        CHECK_FALSE(look.border.has_value());
    }
    SECTION("tonal fills with elevated_bg") {
        p.button_style = helix::ButtonStyle::Tonal;
        const auto look = helix::button_look(p, red, false);
        CHECK(rgb(look.fill) == 0x34343A);
        REQUIRE(look.text.has_value());
        CHECK(is_reddish(*look.text));
    }
    SECTION("tinted washes the accent into the card") {
        p.button_style = helix::ButtonStyle::Tinted;
        const auto look = helix::button_look(p, red, false);
        // Between the card and the accent, nearer the card.
        CHECK(look.fill.red > p.card_bg.red);
        CHECK(look.fill.red < red.red);
        CHECK(look.fill.red - p.card_bg.red < red.red - look.fill.red);
        CHECK(is_reddish(*look.text));
    }
    SECTION("outline has no fill and an accent border") {
        p.button_style = helix::ButtonStyle::Outline;
        const auto look = helix::button_look(p, red, false);
        CHECK(look.fill_opa == LV_OPA_TRANSP);
        REQUIRE(look.border.has_value());
        CHECK(is_reddish(*look.border));
        CHECK(look.border_width >= 2);
    }
    SECTION("a neutral variant takes the plain text color") {
        p.button_style = helix::ButtonStyle::Tonal;
        const auto look = helix::button_look(p, red, /*neutral=*/true);
        REQUIRE(look.text.has_value());
        CHECK(rgb(*look.text) == 0xE8E8EC);
    }
}

// ============================================================================
// ui_button and the dialog confirm
// ============================================================================

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a tonal theme gives a danger button an elevated fill with readable red text",
                 "[ui_button][button_style]") {
    ScopedButtonStyle tonal(helix::ButtonStyle::Tonal);
    const char* attrs[] = {"text", "Stop", "variant", "danger", nullptr};
    auto* btn = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_button", attrs));
    REQUIRE(btn != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const lv_color_t fill = lv_obj_get_style_bg_color(btn, LV_PART_MAIN);
    lv_obj_t* label = first_label(btn);
    REQUIRE(label != nullptr);
    const lv_color_t text = lv_obj_get_style_text_color(label, LV_PART_MAIN);
    CAPTURE(rgb(fill), rgb(text));
    CHECK(rgb(fill) == rgb(theme_manager_get_color("elevated_bg")));
    CHECK(is_reddish(text));
    CHECK(wcag::contrast(text, fill) >= 4.5);

    // Disabled, the label drops its red and dims.
    lv_obj_add_state(btn, LV_STATE_DISABLED);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const lv_color_t off = lv_obj_get_style_text_color(label, LV_PART_MAIN);
    CAPTURE(rgb(off));
    CHECK_FALSE(is_reddish(off));
    CHECK(lv_obj_get_style_text_opa(label, LV_PART_MAIN) < LV_OPA_COVER);
    lv_obj_delete(btn);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "a tonal theme letters a danger split button in readable red, arrow included",
                 "[ui_split_button][button_style]") {
    ScopedButtonStyle tonal(helix::ButtonStyle::Tonal);
    const char* attrs[] = {"text", "Stop", "variant", "danger", "options", "Now\nLater", nullptr};
    auto* sb = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_split_button", attrs));
    REQUIRE(sb != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const lv_color_t fill = lv_obj_get_style_bg_color(sb, LV_PART_MAIN);
    REQUIRE(rgb(fill) == rgb(theme_manager_get_color("elevated_bg")));
    lv_obj_t* main_label = first_label(lv_obj_get_child(sb, 0));
    lv_obj_t* arrow_btn = lv_obj_get_child(sb, 2);
    REQUIRE(main_label != nullptr);
    REQUIRE(arrow_btn != nullptr);
    for (lv_obj_t* part : {main_label, lv_obj_get_child(arrow_btn, 0)}) {
        const lv_color_t text = lv_obj_get_style_text_color(part, LV_PART_MAIN);
        CAPTURE(rgb(fill), rgb(text));
        CHECK(is_reddish(text));
        CHECK(wcag::contrast(text, fill) >= 4.5);
    }
    lv_obj_delete(sb);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a solid theme keeps the danger button filled red",
                 "[ui_button][button_style]") {
    ScopedButtonStyle solid(helix::ButtonStyle::Solid);
    const char* attrs[] = {"text", "Stop", "variant", "danger", nullptr};
    auto* btn = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_button", attrs));
    REQUIRE(btn != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const lv_color_t fill = lv_obj_get_style_bg_color(btn, LV_PART_MAIN);
    const lv_color_t text = lv_obj_get_style_text_color(first_label(btn), LV_PART_MAIN);
    CAPTURE(rgb(fill), rgb(text));
    CHECK(rgb(fill) == rgb(theme_manager_get_color("danger")));
    CHECK(lv_obj_get_style_bg_opa(btn, LV_PART_MAIN) == LV_OPA_COVER);
    CHECK_FALSE(is_reddish(text));
    lv_obj_delete(btn);
}

TEST_CASE_METHOD(LVGLUITestFixture, "a dialog's confirm stays solid under a tonal theme",
                 "[ui_button][button_style][modal_button_row]") {
    ScopedButtonStyle tonal(helix::ButtonStyle::Tonal);
    const char* attrs[] = {"primary_text",    "Stop",   "secondary_text", "Keep Printing",
                           "primary_variant", "danger", nullptr};
    auto* row = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "modal_button_row", attrs));
    REQUIRE(row != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    lv_obj_t* confirm = lv_obj_find_by_name(row, "btn_primary");
    lv_obj_t* cancel = lv_obj_find_by_name(row, "btn_secondary");
    REQUIRE(confirm != nullptr);
    REQUIRE(cancel != nullptr);
    CHECK(rgb(lv_obj_get_style_bg_color(confirm, LV_PART_MAIN)) ==
          rgb(theme_manager_get_color("danger")));
    CHECK(rgb(lv_obj_get_style_bg_color(cancel, LV_PART_MAIN)) ==
          rgb(theme_manager_get_color("elevated_bg")));
    lv_obj_delete(row);
}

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
