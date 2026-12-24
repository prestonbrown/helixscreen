// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_fixtures.h"
#include "../test_helpers/layout_manager_test_access.h"
#include "../test_helpers/scoped_whole_cell_def.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "layout_manager.h"
#include "layout_port.h"
#include "lvgl/lvgl.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

#include <algorithm>
#include <vector>

#include "../catch_amalgamated.hpp"

// Porting a pre-v22 saved home layout onto the square-cell track grid.
//
// The migration that preceded this unplaced every hand-arranged widget, on the
// grounds that config load knows no screen size. It does not, but the first
// grid build does, so the port is deferred rather than impossible. These tests
// pin the three properties that make a deferred port worth having over a reset:
// a proportional grid reproduces the layout exactly, widgets that were flush
// stay flush, and a widget the port cannot seat costs only itself its position.

using namespace helix;

namespace {

/// By value: a reference return here trips -Wdangling-reference, which the
/// build takes as an error.
PortedPlacement by_id(const std::vector<PortedPlacement>& v, const std::string& id) {
    auto it =
        std::find_if(v.begin(), v.end(), [&](const PortedPlacement& p) { return p.id == id; });
    REQUIRE(it != v.end());
    return *it;
}

/// Do any two seated placements share a track?
bool any_overlap(const std::vector<PortedPlacement>& v) {
    for (size_t i = 0; i < v.size(); ++i) {
        if (!v[i].seated)
            continue;
        for (size_t j = i + 1; j < v.size(); ++j) {
            if (!v[j].seated)
                continue;
            const bool x = v[i].col < v[j].col + v[j].colspan && v[j].col < v[i].col + v[i].colspan;
            const bool y = v[i].row < v[j].row + v[j].rowspan && v[j].row < v[i].row + v[i].rowspan;
            if (x && y)
                return true;
        }
    }
    return false;
}

} // namespace

// legacy_grid_cols — the frozen pre-v22 column table

TEST_CASE("legacy_grid_cols: portrait divides width by the 160px target", "[layout_port][grid]") {
    // clamp(width / TARGET_CELL_W_PX, MIN_PORTRAIT_COLS=2, 16)
    CHECK(legacy_grid_cols(480, 800) == 3);
    CHECK(legacy_grid_cols(272, 480) == 2); // 272/160 = 1, floored up to the portrait minimum
    CHECK(legacy_grid_cols(320, 1480) == 2);
}

// legacy_grid_rows — recovered from the layout, not from a table

TEST_CASE("legacy_grid_rows: the tallest placed, enabled widget or the cached count",
          "[layout_port][grid]") {
    struct Row {
        const char* name;
        std::vector<LegacyPlacement> saved;
        int cached;
        int want;
    };
    const Row rows[] = {
        {"tallest placement",
         {{"printer_image", 0, 0, 2, 2}, {"print_status", 0, 2, 2, 2}, {"temperature", 2, 1, 1, 1}},
         0,
         4},
        // A hardware-gated widget had grown the grid; a stale cache does not shrink it.
        {"cache above the placements", {{"printer_image", 0, 0, 2, 2}}, 5, 5},
        {"cache below the placements", {{"printer_image", 0, 0, 2, 2}}, 1, 2},
        {"unpositioned entries",
         {{"printer_image", 0, 0, 2, 2}, {"temperature", -1, -1, 1, 1}},
         0,
         2},
        {"a disabled widget's stale row",
         {{"printer_image", 0, 0, 2, 2, true},
          {"print_status", 0, 2, 2, 2, true},
          {"temp_stack", 2, 5, 1, 1, false}},
         0,
         4},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(legacy_grid_rows(row.saved, row.cached) == row.want);
    }
}

// port_legacy_layout

TEST_CASE("port_legacy_layout: a half-cell widget may land on an odd track",
          "[layout_port][grid]") {
    // printer_image supports half cells on both axes. Spanning 1 of 3 old
    // columns onto a 9-track grid is exactly 3 tracks, which a whole-cell
    // widget could not hold.
    std::vector<LegacyPlacement> saved = {{"printer_image", 1, 0, 1, 1}};
    auto out = port_legacy_layout(saved, 3, 1, 9, 2);

    const auto& p = by_id(out, "printer_image");
    REQUIRE(p.seated);
    CHECK(p.colspan == 3);
    CHECK(p.col == 3);
}

TEST_CASE("port_legacy_layout: a collision costs only the colliding widget",
          "[layout_port][grid]") {
    // Two widgets stacked in a 1x2 old grid, ported onto a grid one cell tall.
    // The second cannot be seated; the first must keep its position, and the
    // loser must come back unseated rather than overlapping or vanishing.
    // The loser must be a whole-cell widget: one that snaps by a single track
    // could seat in the remainder and there would be no collision to observe.
    ScopedWholeCellDef whole_cell("width_sensor");
    const auto* loser = find_widget_def("width_sensor");
    REQUIRE(loser != nullptr);
    REQUIRE_FALSE(loser->supports_half_col);
    REQUIRE_FALSE(loser->supports_half_row);

    std::vector<LegacyPlacement> saved = {
        {"printer_image", 0, 0, 1, 1},
        {"width_sensor", 0, 1, 1, 1},
    };
    auto out = port_legacy_layout(saved, 1, 2, 2, 2);

    REQUIRE(out.size() == 2);
    CHECK(by_id(out, "printer_image").seated);
    CHECK_FALSE(by_id(out, "width_sensor").seated);
    CHECK(by_id(out, "width_sensor").col == -1);
    CHECK_FALSE(any_overlap(out));
}

TEST_CASE(
    "port_legacy_layout: a widget that cannot grow into a sliver gives back the rest of a cell",
    "[layout_port][grid]") {
    // The picture's edge lands at track 3 and fan_stack's at track 4. With the
    // picture held to three tracks it cannot close the one-track strip, so it
    // gives a track back and the strip becomes a whole cell.
    auto* picture = const_cast<PanelWidgetDef*>(find_widget_def("printer_image"));
    REQUIRE(picture != nullptr);
    const PanelWidgetDef saved_def = *picture;
    picture->max_colspan = 3;
    REQUIRE(picture->effective_min_colspan() <= 2);

    std::vector<LegacyPlacement> saved = {
        {"printer_image", 0, 0, 4, 2},
        {"fan_stack", 6, 0, 10, 2},
    };
    auto out = port_legacy_layout(saved, 16, 2, 10, 2);
    *picture = saved_def;

    const auto p = by_id(out, "printer_image");
    const auto f = by_id(out, "fan_stack");
    REQUIRE(p.seated);
    REQUIRE(f.seated);
    CHECK(p.colspan == 2);
    CHECK(f.col - (p.col + p.colspan) == GridLayout::TRACKS_PER_CELL);
}

// ui_is_portrait exposes orientation to XML so <if cond="ui_is_portrait eq 1">
//        can branch a panel's layout inside its one file.
//
// ui_breakpoint classifies the cramped-axis *tier* and cannot answer "is this
// portrait" -- 480x800 and 800x480 can land on the same tier. This subject is
// the missing piece: 1 for any portrait class, 0 otherwise.
// ui_is_ultrawide is its sibling for the >2.5:1 class and shares its sources.
//
// Two sources, in priority order (#1255):
//   1. LayoutManager::type() once initialized -- override-aware, so a --layout
//      override and the XML that branches on ui_is_portrait agree.
//   2. detect_layout_type() of the live display -- the startup seed and the
//      fallback before LayoutManager (Phase 8b) is constructed.
//
// The name is pinned exactly -- "ui_is_portrait" is the API XML depends on, and
// a typo there fails silently at the cond= site, the worst failure mode
// available.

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
/// test_vertical_breakpoint.cpp. theme_manager writes into a SHARED XML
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
