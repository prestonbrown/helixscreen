// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_vertical_breakpoint_subject.cpp
 * @brief ui_breakpoint_v carries the vertical tier; ui_breakpoint keeps the cramped one.
 *
 * The two subjects disagree only on a panel much taller than wide, so that case
 * is the load-bearing one: landscape and square displays have min(w,h) == h.
 * Every ref_value in ui_xml/ on ui_breakpoint is written against the cramped tier.
 */

#include "ui_breakpoint.h"

#include "../test_fixtures.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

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

} // namespace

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
