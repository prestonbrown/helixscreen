// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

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

int subject_value(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_int(s);
}

/// Puts the fixture's display geometry back on the way out: theme_manager writes
/// the responsive px consts into a shared XML scope that later tests read.
struct RestoreDisplayConsts {
    lv_display_t* prev = lv_display_get_default();

    ~RestoreDisplayConsts() {
        if (prev != nullptr) {
            lv_display_set_default(prev);
            theme_manager_refresh_layout_constants(prev);
        }
    }
};

std::string resolved(const std::unordered_map<std::string, std::string>& m, const char* name) {
    auto it = m.find(name);
    REQUIRE(it != m.end());
    return it->second;
}

} // namespace

// ui_breakpoint_v carries the vertical tier; ui_breakpoint keeps the cramped one.
//
// The two subjects disagree only on a panel much taller than wide, so that case
// is the load-bearing one: landscape and square displays have min(w,h) == h.
// Every ref_value in ui_xml/ on ui_breakpoint is written against the cramped tier.

TEST_CASE_METHOD(XMLTestFixture, "ui_breakpoint_v reads the vertical axis",
                 "[theme][breakpoints][1209][vertical-subject]") {
    RestoreDisplayConsts restore;

    SECTION("ultratall portrait — the two ladders diverge, which is the whole point") {
        lv_display_t* d = make_test_display(320, 1480);
        theme_manager_refresh_layout_constants(d);

        CHECK(subject_value("ui_breakpoint") == to_int(UiBreakpoint::Tiny));
        CHECK(subject_value("ui_breakpoint_v") == to_int(UiBreakpoint::XXLarge));

        lv_display_delete(d);
    }

    SECTION("landscape — both ladders agree, zero regression") {
        for (auto wh :
             {std::pair<int32_t, int32_t>{800, 480}, std::pair<int32_t, int32_t>{1024, 600},
              std::pair<int32_t, int32_t>{480, 272}}) {
            INFO(wh.first << "x" << wh.second);
            lv_display_t* d = make_test_display(wh.first, wh.second);
            theme_manager_refresh_layout_constants(d);

            CHECK(subject_value("ui_breakpoint_v") == subject_value("ui_breakpoint"));

            lv_display_delete(d);
        }
    }

    SECTION("532x300 takes the micro tier: at tiny the filament buttons overflow it") {
        lv_display_t* d = make_test_display(532, 300);
        theme_manager_refresh_layout_constants(d);
        CHECK(subject_value("ui_breakpoint") == to_int(UiBreakpoint::Micro));
        lv_display_delete(d);
    }

    SECTION("the STARTUP publish reads the vertical axis, not only the rotation path") {
        // Every other section drives the refresh path; a display that is never
        // rotated gets its tier from init alone.
        lv_display_t* d = make_test_display(320, 1480);
        theme_manager_init(d, theme_manager_is_dark_mode());

        CHECK(subject_value("ui_breakpoint_v") == to_int(UiBreakpoint::XXLarge));
        CHECK(subject_value("ui_breakpoint") == to_int(UiBreakpoint::Tiny));

        lv_display_delete(d);
    }

    SECTION("rotation republishes it — a stale vertical tier survives an axis swap") {
        lv_display_t* tall = make_test_display(320, 1480);
        theme_manager_refresh_layout_constants(tall);
        REQUIRE(subject_value("ui_breakpoint_v") == to_int(UiBreakpoint::XXLarge));
        lv_display_delete(tall);

        lv_display_t* wide = make_test_display(1480, 320);
        theme_manager_refresh_layout_constants(wide);
        CHECK(subject_value("ui_breakpoint_v") == to_int(UiBreakpoint::Tiny));
        lv_display_delete(wide);
    }
}

// Height tokens must resolve from the vertical axis, not the narrow one (#1209)
//
// min(width, height) suits what the narrow axis constrains (fonts, horizontal
// padding, column counts) and not heights: a 320x1480 panel classifies as TINY
// from 320 despite having 1480px to stack into.
//
// Height tokens resolve from a second, vertical ladder that shares breakpoint_for()
// and theme_manager_get_breakpoint_suffix() with the narrow one. The
// `ui_breakpoint` subject keeps the cramped tier: every bind_flag_if_eq /
// bind_style_if ref_value in ui_xml/ is written against it.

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
