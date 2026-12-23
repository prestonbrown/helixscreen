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

/// Bufferless display: the axis accessors only read the resolution.
lv_display_t* make_test_display(int32_t w, int32_t h) {
    return lv_display_create(w, h);
}

std::string resolved(const std::unordered_map<std::string, std::string>& m, const char* name) {
    auto it = m.find(name);
    REQUIRE(it != m.end());
    return it->second;
}

} // namespace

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
