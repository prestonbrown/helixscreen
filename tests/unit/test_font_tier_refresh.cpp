// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A runtime breakpoint change moves the type and the preset sizes, not just the boxes (#1210),
// registering the larger faces startup skipped.

#include "ui_breakpoint.h"
#include "ui_button.h"
#include "ui_icon.h"
#include "ui_switch.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "asset_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

// TEST_MIRROR_OK: token() reads an XML const; it shares only its name with log_redact token()
/// Read a token out of the "globals" XML scope. Fails the test if absent —
/// a missing font token is itself the bug this file guards.
std::string token(const char* name) {
    const char* v = lv_xml_get_const(nullptr, name);
    REQUIRE(v != nullptr);
    return std::string(v);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "Only a rising breakpoint registers more font tiers",
                 "[application][assets][fonts][theme][1210]") {
    // Start from a small screen, as an AD5M or a 480x320 panel would.
    AssetManager::reset_for_test();
    const int base = AssetManager::register_fonts_for_tier(to_int(UiBreakpoint::Small));
    CHECK(base > 0);
    CHECK(AssetManager::fonts_registered());
    CHECK(AssetManager::registered_font_tier() == to_int(UiBreakpoint::Small));

    // Now the window is dragged up past every boundary at once.
    const int rise = AssetManager::register_fonts_for_tier(to_int(UiBreakpoint::XXLarge));
    CHECK(AssetManager::registered_font_tier() == to_int(UiBreakpoint::XXLarge));

    // Only the *additional* tiers, not the whole table again: the faces the
    // registration table adds above SMALL.
    const auto names_at = [](UiBreakpoint bp) {
        return AssetManager::text_font_names_for_breakpoint(to_int(bp)).size();
    };
    REQUIRE(names_at(UiBreakpoint::XXLarge) > names_at(UiBreakpoint::Small));
    CHECK(rise ==
          static_cast<int>(names_at(UiBreakpoint::XXLarge) - names_at(UiBreakpoint::Small)));

    // One representative face per gate must now resolve.
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_26") != nullptr); // medium gate
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_28") != nullptr); // large gate
#if HELIX_MAX_FONT_TIER >= 5
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_32") != nullptr); // xlarge gate
#endif
#if HELIX_MAX_FONT_TIER >= 6
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_40") != nullptr); // xxlarge gate
    // The high-DPI rungs must resolve too. theme_manager only adopts a scaled
    // face after lv_xml_get_font_silent() confirms it, so a face that is
    // compiled and linked but never registered leaves the scale silently
    // falling back to the unscaled tier font.
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_48") != nullptr);
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_64") != nullptr);
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_bold_64") != nullptr);
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_light_40") != nullptr);
#endif
    // The same tier or a lower one is a no-op: the faces are static .rodata and live widgets
    // hold pointers into them.
    for (const auto bp : {UiBreakpoint::XXLarge, UiBreakpoint::Micro, UiBreakpoint::Small}) {
        CAPTURE(to_int(bp));
        CHECK(AssetManager::register_fonts_for_tier(to_int(bp)) == 0);
    }
    CHECK(AssetManager::registered_font_tier() == to_int(UiBreakpoint::XXLarge));
    // The micro-only 8px faces come with the first call whatever the tier.
    CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_8") != nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A runtime resize moves font tokens, icon faces and switch presets",
                 "[ui_icon][ui_switch][theme][fonts][1210]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);
    const char* attrs[] = {"src", "home", "size", "sm", nullptr};
    const char* btn_attrs[] = {"text", "Home", "icon", "home", nullptr};
    // <icon> and <ui_button icon=...> resolve icon_font_sm through separate process-lifetime
    // caches.
    const auto check_icons = [&](const char* face) {
        lv_obj_t* icon = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "icon", attrs));
        REQUIRE(icon != nullptr);
        CHECK(lv_obj_get_style_text_font(icon, LV_PART_MAIN) == lv_xml_get_font(nullptr, face));
        lv_obj_delete(icon);
        lv_obj_t* btn =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_button", btn_attrs));
        REQUIRE(btn != nullptr);
        lv_obj_t* glyph = ui_button_get_icon(btn);
        REQUIRE(glyph != nullptr);
        CHECK(lv_obj_get_style_text_font(glyph, LV_PART_MAIN) == lv_xml_get_font(nullptr, face));
        lv_obj_delete(btn);
    };
    const auto check_switch = [&](int w, int h) {
        lv_obj_t* sw = ui_switch_create_themed(test_screen(), "medium");
        REQUIRE(sw != nullptr);
        CHECK(lv_obj_get_style_width(sw, LV_PART_MAIN) == w);
        CHECK(lv_obj_get_style_height(sw, LV_PART_MAIN) == h);
        lv_obj_delete(sw);
    };
    {
        ScopedResolution micro(disp, 480, 272);
        theme_manager_refresh_layout_constants(disp);
        CHECK(token("font_body") == "noto_sans_12");
        CHECK(token("icon_font_sm") == "mdi_icons_16");
        check_icons("mdi_icons_16");
        check_switch(40, 20);
    }
    {
        // noto_sans_32 is a face startup skips on an 800x480 panel: the refresh registers the
        // tier before it points the token there.
        ScopedResolution xlarge(disp, 800, 1024);
        theme_manager_refresh_layout_constants(disp);
        CHECK(token("font_heading") == "noto_sans_32");
        CHECK(lv_xml_get_font_silent(nullptr, "noto_sans_32") != nullptr);
        CHECK(token("icon_font_sm") == "mdi_icons_32");
        check_icons("mdi_icons_32");
    }
    {
        ScopedResolution medium(disp, 800, 480);
        theme_manager_refresh_layout_constants(disp);
        check_switch(80, 40);
    }
    // Put the token table back where the rest of the suite expects it.
    theme_manager_refresh_layout_constants(disp);
}

// Same shape again — the <icon> widget memoizes icon_font_* per size

// Notes section of #1210 — ui_switch_init_size_presets() had the same shape

// scripts/translations/registered_text_fonts.txt lists the text face names each
// breakpoint registers. A scaled-up font token resolves only to a registered
// name, so the CJK filename bake and prune read it to size their bins.
// HELIX_UPDATE_GOLDEN=1 rewrites it.
TEST_CASE_METHOD(XMLTestFixture,
                 "Each breakpoint registers the text faces the registered-fonts file lists",
                 "[font_tier][cjk_filename]") {
    std::string expected;
    for (int tier = 0; tier <= 6; ++tier) {
        expected += std::to_string(tier) + ":";
        for (const auto& name : AssetManager::text_font_names_for_breakpoint(tier))
            expected += " " + name;
        expected += "\n";
    }
    const std::string path = "scripts/translations/registered_text_fonts.txt";
    if (std::getenv("HELIX_UPDATE_GOLDEN")) {
        std::ofstream(path) << expected;
        WARN("rewrote " << path);
    } else {
        std::ifstream in(path);
        REQUIRE(in.good());
        const std::string actual((std::istreambuf_iterator<char>(in)),
                                 std::istreambuf_iterator<char>());
        CHECK(actual == expected);
    }
}
