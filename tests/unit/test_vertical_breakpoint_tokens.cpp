// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_vertical_breakpoint_tokens.cpp
 * @brief Height tokens must resolve from the vertical axis, not the narrow one (#1209)
 *
 * min(width, height) suits what the narrow axis constrains (fonts, horizontal
 * padding, column counts) and not heights: a 320x1480 panel classifies as TINY
 * from 320 despite having 1480px to stack into.
 *
 * Height tokens resolve from a second, vertical ladder that shares breakpoint_for()
 * and theme_manager_get_breakpoint_suffix() with the narrow one. The
 * `ui_breakpoint` subject keeps the cramped tier: every bind_flag_if_eq /
 * bind_style_if ref_value in ui_xml/ is written against it.
 */

#include "ui_breakpoint.h"

#include "../test_fixtures.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <string>
#include <unordered_map>
#include <utility>

#include "../catch_amalgamated.hpp"

namespace {

/// Height tokens on the vertical ladder, with their value at the 1480px axis of a
/// 320x1480 panel (XXLARGE, from ui_xml/globals.xml). The dialog content caps are
/// vertical maxima too.
const std::pair<const char*, const char*> kHeightTokens[] = {
    {"button_height", "96"},
    {"button_height_sm", "56"},
    {"button_height_lg", "128"},
    {"modal_button_height", "96"},
    {"header_height", "80"},
    {"wizard_dropdown_height", "80"},
    {"ams_title_row_height", "80"},
    {"temp_card_height", "112"},
    {"dialog_content_max", "800"},
    {"dialog_content_recovery_max", "642"},
    {"dialog_content_pinned_max", "414"},
    {"spinner_lg", "96"},
};

/// Bufferless display: the axis accessors only read the resolution.
lv_display_t* make_test_display(int32_t w, int32_t h) {
    return lv_display_create(w, h);
}

// TEST_MIRROR_OK: token() reads an XML const; it shares only its name with log_redact token()
/// Read a token out of the "globals" XML scope, failing the test if absent.
std::string token(const char* name) {
    const char* v = lv_xml_get_const(nullptr, name);
    REQUIRE(v != nullptr);
    return std::string(v);
}

std::string resolved(const std::unordered_map<std::string, std::string>& m, const char* name) {
    auto it = m.find(name);
    REQUIRE(it != m.end());
    return it->second;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "A tall portrait panel gets full-height controls",
                 "[theme][breakpoints][1209]") {
    // 320x1480 Waveshare 11.9": cramped axis 320 → TINY, vertical axis 1480 → XXLARGE.
    lv_display_t* d = make_test_display(320, 1480);
    const auto tokens = theme_manager_resolve_px_tokens(d);

    for (const auto& [name, value] : kHeightTokens) {
        INFO("token: " << name);
        CHECK(resolved(tokens, name) == value);
    }

    // Everything else still resolves from the cramped axis.
    CHECK(resolved(tokens, "space_lg") == "8");     // _tiny
    CHECK(resolved(tokens, "space_md") == "6");     // _tiny
    CHECK(resolved(tokens, "field_w_num") == "76"); // no _tiny → falls back to _small

    lv_display_delete(d);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "A text field is sized for the font it holds, not the screen height",
                 "[theme][breakpoints][input_height]") {
    // Body text follows the cramped axis, so the field holding it does too: a
    // narrow portrait panel keeps a one-line field instead of a tall empty box.
    CHECK_FALSE(theme_manager_token_uses_vertical_axis("input_height"));

    lv_display_t* narrow = make_test_display(272, 480);
    CHECK(resolved(theme_manager_resolve_px_tokens(narrow), "input_height") == "32"); // _micro
    lv_display_delete(narrow);

    lv_display_t* tall = make_test_display(320, 1480);
    CHECK(resolved(theme_manager_resolve_px_tokens(tall), "input_height") == "48"); // _tiny
    lv_display_delete(tall);
}

// Both registration sites must agree — a token that gets the vertical tier at
// startup and the cramped tier on resize is worse than not doing this at all.

TEST_CASE_METHOD(XMLTestFixture, "The refresh path applies exactly what the resolver returns",
                 "[theme][breakpoints][1209]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    {
        ScopedResolution portrait(disp, 320, 1480);
        theme_manager_refresh_layout_constants(disp);

        const auto tokens = theme_manager_resolve_px_tokens(disp);
        for (const auto& [name, value] : tokens) {
            INFO("token: " << name);
            CHECK(token(name.c_str()) == value);
        }

        // Spelled out, so a resolver that agreed with a broken applier still fails.
        CHECK(token("button_height") == "96");
        CHECK(token("dialog_content_max") == "800");
        CHECK(token("space_lg") == "8");

        // The subject XML binds against keeps the cramped tier.
        lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
        REQUIRE(bp != nullptr);
        CHECK(lv_subject_get_int(bp) == to_int(UiBreakpoint::Tiny));
    }

    // Put the token table back where the rest of the suite expects it.
    theme_manager_refresh_layout_constants(disp);
    CHECK(token("button_height") == "52");
}

TEST_CASE_METHOD(XMLTestFixture, "nav_width keeps its own horizontal ladder across a refresh",
                 "[theme][breakpoints][1209]") {
    lv_display_t* disp = lv_display_get_default();
    REQUIRE(disp != nullptr);

    {
        // 2400x480 ultrawide: the nav strip stays slim (_small, 76px) rather
        // than taking the 104px the narrow axis (480 → MEDIUM) would pick.
        ScopedResolution ultrawide(disp, 2400, 480);
        theme_manager_refresh_layout_constants(disp);
        CHECK(token("nav_width") == "76");
    }

    theme_manager_refresh_layout_constants(disp);
    CHECK(token("nav_width") == "76"); // 800x480 → hor ≤ 900 → _small
}

// motion_mode_row_h cannot reference another token (a "#name" px value is kept as
// a literal string), so its ladder repeats button_height's by hand. This pins the
// copy: button_height at every tier but 480x320, which takes button_height_sm.
TEST_CASE_METHOD(XMLTestFixture, "motion_mode_row_h follows button_height except at tiny",
                 "[theme][breakpoints][motion-layout]") {
    const std::pair<int32_t, int32_t> kTiers[] = {{480, 272},  {480, 320},  {640, 400},  {800, 480},
                                                  {1024, 600}, {1280, 720}, {1920, 1080}};
    for (const auto& [w, h] : kTiers) {
        lv_display_t* d = make_test_display(w, h);
        const auto tokens = theme_manager_resolve_px_tokens(d);
        const bool tiny = breakpoint_for(h) == UiBreakpoint::Tiny;
        INFO(w << "x" << h);
        CHECK(resolved(tokens, "motion_mode_row_h") ==
              resolved(tokens, tiny ? "button_height_sm" : "button_height"));
        lv_display_delete(d);
    }
}
