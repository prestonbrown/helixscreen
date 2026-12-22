// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_is_portrait_subject.cpp
 * @brief ui_is_portrait exposes orientation to XML so <if cond="ui_is_portrait eq 1">
 *        can branch a panel's layout inside its one file.
 *
 * ui_breakpoint classifies the cramped-axis *tier* and cannot answer "is this
 * portrait" -- 480x800 and 800x480 can land on the same tier. This subject is
 * the missing piece: 1 for any portrait class, 0 otherwise.
 * ui_is_ultrawide is its sibling for the >2.5:1 class and shares its sources.
 *
 * Two sources, in priority order (#1255):
 *   1. LayoutManager::type() once initialized -- override-aware, so a --layout
 *      override and the XML that branches on ui_is_portrait agree.
 *   2. detect_layout_type() of the live display -- the startup seed and the
 *      fallback before LayoutManager (Phase 8b) is constructed.
 *
 * The name is pinned exactly -- "ui_is_portrait" is the API XML depends on, and
 * a typo there fails silently at the cond= site, the worst failure mode
 * available.
 */

#include "../test_fixtures.h"
#include "../test_helpers/layout_manager_test_access.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "layout_manager.h"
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

/// Puts the fixture's display geometry and LayoutManager back on the way out --
/// see the identical helper (and its comment) in
/// test_vertical_breakpoint_subject.cpp. theme_manager writes into a SHARED XML
/// scope, so leaving a test display registered leaks its geometry into every
/// later test in the binary; an init'd LayoutManager likewise leaks its type.
///
/// The constructor reset is just as important as the destructor one:
/// LayoutManager is a singleton shared across every test file in this binary,
/// and cases in test_layout_manager.cpp / test_grid_layout.cpp leave it init'd.
/// Without resetting on entry, the fallback-path tests see a stale type instead
/// of detect_layout_type().
struct RestoreDisplayConsts {
    lv_display_t* prev = lv_display_get_default();

    RestoreDisplayConsts() {
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());
    }

    ~RestoreDisplayConsts() {
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());
        if (prev != nullptr) {
            lv_display_set_default(prev);
            theme_manager_refresh_layout_constants(prev);
        }
    }
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "every resolution change republishes both orientation subjects",
                 "[theme][layout][is-portrait-subject][is-ultrawide-subject]") {
    RestoreDisplayConsts restore;

    // LayoutManager is not init'd, so the display's own geometry decides. 800x480 and 480x800
    // share a ui_breakpoint tier; 1920x440 and 1920x480 share theirs with ordinary screens.
    struct Row {
        int32_t w;
        int32_t h;
        int portrait;
        int ultrawide;
    };
    const Row rows[] = {
        {800, 480, 0, 0},  {480, 800, 1, 0},  {1024, 600, 0, 0}, {480, 272, 0, 0},
        {272, 480, 1, 0},  {320, 1480, 1, 0}, {1480, 320, 0, 1}, {1920, 440, 0, 1},
        {440, 1920, 1, 0}, {1920, 480, 0, 1}, {1280, 720, 0, 0}, {1920, 400, 0, 1},
        {1200, 480, 0, 0},
    };
    for (const Row& row : rows) {
        INFO(row.w << "x" << row.h);
        lv_display_t* d = make_test_display(row.w, row.h);
        theme_manager_refresh_layout_constants(d);
        CHECK(subject_value("ui_is_portrait") == row.portrait);
        CHECK(subject_value("ui_is_ultrawide") == row.ultrawide);
        lv_display_delete(d);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "the startup publish sets both orientation subjects",
                 "[theme][layout][is-portrait-subject][is-ultrawide-subject]") {
    // A display that is never rotated only ever gets what theme_manager_init() publishes.
    RestoreDisplayConsts restore;

    lv_display_t* tall = make_test_display(480, 800);
    theme_manager_init(tall, theme_manager_is_dark_mode());
    CHECK(subject_value("ui_is_portrait") == 1);
    lv_display_delete(tall);

    lv_display_t* wide = make_test_display(1920, 440);
    theme_manager_init(wide, theme_manager_is_dark_mode());
    CHECK(subject_value("ui_is_ultrawide") == 1);
    lv_display_delete(wide);
}

TEST_CASE_METHOD(XMLTestFixture, "a LayoutManager override decides the orientation subjects",
                 "[theme][layout][is-portrait-subject][is-ultrawide-subject][1255]") {
    RestoreDisplayConsts restore;
    auto& lm = helix::LayoutManager::instance();

    lm.init(1024, 600);
    theme_manager_refresh_orientation();
    CHECK(subject_value("ui_is_portrait") == 0);

    // --layout=portrait on landscape hardware, set mid-session.
    lm.set_override("portrait");
    lm.init(1024, 600);
    REQUIRE(lm.type() == helix::LayoutType::PORTRAIT);
    theme_manager_refresh_orientation();
    CHECK(subject_value("ui_is_portrait") == 1);
    lv_display_t* landscape = make_test_display(800, 480);
    theme_manager_refresh_layout_constants(landscape); // the physical display does not win
    CHECK(subject_value("ui_is_portrait") == 1);

    LayoutManagerTestAccess::reset(lm);
    lm.init(1024, 600);
    theme_manager_refresh_orientation();
    CHECK(subject_value("ui_is_portrait") == 0);

    LayoutManagerTestAccess::reset(lm);
    lm.set_override("ultrawide");
    lm.init(800, 480);
    REQUIRE(lm.type() == helix::LayoutType::ULTRAWIDE);
    theme_manager_refresh_layout_constants(landscape);
    CHECK(subject_value("ui_is_ultrawide") == 1);
    CHECK(subject_value("ui_is_portrait") == 0);
    lv_display_delete(landscape);
}

TEST_CASE("is_ultrawide_aspect is the one 2.5:1 threshold",
          "[theme][layout][is-ultrawide-subject]") {
    CHECK(helix::is_ultrawide_aspect(1001, 400));
    CHECK_FALSE(helix::is_ultrawide_aspect(1000, 400));
    CHECK_FALSE(helix::is_ultrawide_aspect(1920, 0));
    // detect_layout_type applies it after the micro/tiny classes
    CHECK(helix::detect_layout_type(1001, 400) == helix::LayoutType::ULTRAWIDE);
    CHECK(helix::detect_layout_type(480, 150) == helix::LayoutType::MICRO);
}
