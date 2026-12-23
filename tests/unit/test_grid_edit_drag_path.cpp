// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"

#include "../test_fixtures.h"
#include "../test_helpers/grid_edit_mode_test_access.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "../test_helpers/scoped_whole_cell_def.h"
#include "config.h"
#include "grid_edit_cross_page.h"
#include "grid_edit_drop.h"
#include "grid_edit_mode.h"
#include "grid_edit_press_motion.h"
#include "grid_layout.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

#include <cmath>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

// Real drags through GridEditMode's own event handlers: handle_drag_move() reads
// current_metrics() and CellMetrics::gutter itself, and handle_drag_start()
// classifies a gesture from the press origin (#1169).

using namespace helix;
using helix_test::ScopedPointerIndev;

namespace {

/// The finger rests this long after landing before its first move, with no
/// read between: the move that crosses the drag threshold comes after the lift
/// window (kFlickLiftWindowMs) has closed, so it grabs in that read.
constexpr uint32_t kRestBeforeDragMs = 300;
static_assert(kRestBeforeDragMs >= kFlickLiftWindowMs, "the rest outlasts the lift window");

/// Forwards LV_EVENT_PRESSING to the GridEditMode instance under test — the
/// same wiring HomePanel::on_home_grid_pressing uses in production
/// (src/ui/home/ui_panel_home.cpp), minus the safe-event-cb exception handling this
/// test doesn't need.
void forward_pressing(lv_event_t* e) {
    auto* em = static_cast<GridEditMode*>(lv_event_get_user_data(e));
    em->handle_pressing(e);
}

/// A container with a real grid descriptor and gutter, one "humidity" widget at
/// the origin, and a config page holding just it. The widget lives on a second
/// page because PanelWidgetConfig::load() appends registry defaults to page 0.
struct DragScene {
    static constexpr size_t kPage = 1;
    lv_obj_t* container = nullptr;
    lv_obj_t* widget = nullptr;
    PanelWidgetConfig* config = nullptr;
    std::string panel_id;
    // LVGL stores these pointers, so they must outlive the container.
    std::vector<int32_t> col_dsc;
    std::vector<int32_t> row_dsc;

    DragScene(lv_obj_t* parent, std::string id, int content_w, int content_h, int ncols, int nrows,
              int colspan, int rowspan)
        : panel_id(std::move(id)) {
        // theme_manager_get_spacing() reads "ui_xml" relative to the cwd: from anywhere but
        // the repo root the gutter is 0 and the tests prove nothing.
        const int gutter = GridLayout::gutter_px();
        REQUIRE(gutter > 0);

        container = lv_obj_create(parent);
        lv_obj_set_scrollable(container, false);
        lv_obj_set_style_pad_all(container, 0, 0);
        lv_obj_set_style_border_width(container, 0, 0);
        lv_obj_set_size(container, content_w, content_h);
        col_dsc = GridLayout::make_col_dsc(ncols);
        row_dsc = GridLayout::make_row_dsc(nrows);
        lv_obj_set_grid_dsc_array(container, col_dsc.data(), row_dsc.data());
        lv_obj_set_style_pad_column(container, gutter, 0);
        lv_obj_set_style_pad_row(container, gutter, 0);

        widget = lv_obj_create(container);
        lv_obj_set_name(widget, "humidity");
        lv_obj_set_scrollable(widget, false);
        lv_obj_set_grid_cell(widget, LV_GRID_ALIGN_STRETCH, 0, colspan, LV_GRID_ALIGN_STRETCH, 0,
                             rowspan);
        lv_obj_update_layout(container);

        auto* cfg = Config::get_instance();
        cfg->set<nlohmann::json>(
            cfg->df() + "panel_widgets/" + panel_id,
            nlohmann::json{{"main_page_index", 0},
                           {"next_page_id", 2},
                           {"pages",
                            {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                             {{"id", "spy"},
                              {"widgets",
                               {{{"id", "humidity"},
                                 {"enabled", true},
                                 {"col", 0},
                                 {"row", 0},
                                 {"colspan", colspan},
                                 {"rowspan", rowspan}}}}}}}});
        auto& mgr = PanelWidgetManager::instance();
        mgr.get_widget_config(panel_id).mark_dirty();
        mgr.clear_panel_config(panel_id);
        config = &mgr.get_widget_config(panel_id);
        // An unregistered ID is dropped silently, which would look like a wrong snap target.
        REQUIRE(config->page_entries(kPage).size() == 1);
    }

    ~DragScene() {
        PanelWidgetManager::instance().clear_panel_config(panel_id);
    }

    DragScene(const DragScene&) = delete;
    DragScene& operator=(const DragScene&) = delete;

    /// Enter edit mode with the widget selected and pressing events wired.
    void enter(GridEditMode& em) {
        em.enter(container, config, kPage);
        em.select_widget(widget);
        REQUIRE(em.selected_widget() == widget);
        lv_obj_add_event_cb(container, forward_pressing, LV_EVENT_PRESSING, &em);
    }

    lv_area_t coords() const {
        lv_area_t area;
        lv_obj_get_coords(widget, &area);
        return area;
    }
};

lv_point_t center_of(const lv_area_t& a) {
    return {(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
}

/// The finger lands and rests long enough that the next move grabs.
void press_and_rest(ScopedPointerIndev& indev, lv_point_t at) {
    indev.send(at.x, at.y, LV_INDEV_STATE_PRESSED);
    lv_tick_inc(kRestBeforeDragMs);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "GridEditMode: real drag lands on the gutter-aware snap target",
                 "[grid_edit][grid_edit_drag]") {
    ScopedWholeCellDef whole_cell("humidity");
    // current_metrics() reads the breakpoint subject, which the fixture's 800x480 display
    // resolves to Medium. 715x475 gives Medium a 12x8 grid of exact 55px tracks, so no
    // LVGL remainder distribution muddies the arithmetic.
    REQUIRE(as_breakpoint(lv_subject_get_int(theme_manager_get_breakpoint_subject())) ==
            UiBreakpoint::Medium);
    constexpr int kCellPx = 55, content_w = 715, content_h = 475;
    const auto dims = GridLayout::get_dimensions(UiBreakpoint::Medium, content_w, content_h);
    REQUIRE(dims.cols == 12);
    REQUIRE(dims.rows == 8);
    const int gutter = GridLayout::gutter_px();
    REQUIRE(content_w == dims.cols * kCellPx + (dims.cols - 1) * gutter);

    constexpr int STEP = GridLayout::TRACKS_PER_CELL;
    DragScene scene(test_screen(), "test_grid_edit_drag_path", content_w, content_h, dims.cols,
                    dims.rows, STEP, STEP);
    GridEditMode em;
    scene.enter(em);

    // Held to whole cells, the reachable targets are even tracks. Track 8 versus 10 is
    // decided at track 9: the landing point sits midway between where the true pitch and a
    // gutter-blind content/n pitch put that boundary, so ignoring the gutter lands on 10.
    constexpr int kExpectedCol = 4 * STEP;
    constexpr int kExpectedRow = 1 * STEP;
    const float pitch = static_cast<float>(content_w + gutter) / static_cast<float>(dims.cols);
    const float blind = static_cast<float>(content_w) / static_cast<float>(dims.cols);
    lv_area_t content;
    lv_obj_get_content_coords(scene.container, &content);
    const int target_x =
        content.x1 +
        static_cast<int>(std::lround((kExpectedCol + STEP * 0.5f) * (pitch + blind) / 2.0f));
    const int target_y = content.y1 + kExpectedRow * (kCellPx + gutter);

    // Moving to the widget's top-left starts the drag with a zero drag offset, so the last
    // point is the widget's new top-left.
    ScopedPointerIndev indev;
    const lv_area_t sel = scene.coords();
    press_and_rest(indev, center_of(sel));
    indev.send(sel.x1, sel.y1, LV_INDEV_STATE_PRESSED);
    indev.send(target_x, target_y, LV_INDEV_STATE_PRESSED);

    CHECK(GridEditModeTestAccess::snap_col(em) == kExpectedCol);
    CHECK(GridEditModeTestAccess::snap_row(em) == kExpectedRow);
    em.exit();
}

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: snap target reflects the container's actual row count, "
                 "not the breakpoint's",
                 "[grid_edit][grid_edit_drag]") {
    // PanelWidgetManager sizes the row axis from the rows in use, so a page with one widget
    // on row 0 has a single row track where the breakpoint table asks for many.
    constexpr int kContentW = 715, kCellPx = 80;
    const int ncols = GridLayout::get_cols(UiBreakpoint::Medium, kContentW, kContentW);
    REQUIRE(ncols == 12);
    REQUIRE(GridLayout::get_rows(UiBreakpoint::Medium, kContentW, kContentW) > 1);

    // Two columns wide and 80px tall, so a center press is clear of every resize edge.
    DragScene scene(test_screen(), "test_grid_edit_drag_path_row_divergence", kContentW, kCellPx,
                    ncols, 1, 2, 1);
    GridEditMode em;
    scene.enter(em);

    ScopedPointerIndev indev;
    const lv_area_t sel = scene.coords();
    press_and_rest(indev, center_of(sel));
    indev.send(sel.x1, sel.y1, LV_INDEV_STATE_PRESSED);
    lv_area_t content;
    lv_obj_get_content_coords(scene.container, &content);
    indev.send(sel.x1, content.y1 + kCellPx + 500, LV_INDEV_STATE_PRESSED);

    // Far below the single row: the only row this grid has is 0.
    CHECK(GridEditModeTestAccess::snap_row(em) == 0);
    em.exit();
}

// How a released home-grid edit drag resolves: move its widget, create
// a page before the first or past the last one, swap it with the widget it
// lands on, return to its origin page, or snap back
// (prestonbrown/helixscreen#1638, prestonbrown/helixscreen#1503).

using helix::GridLayout;

namespace {

/// A 12x8 track grid, and a one-cell widget of two tracks each way.
constexpr int kCols = 12;
constexpr int kRows = 8;

} // namespace

// --- placement_refusal: the check behind `ctl home place` -------------------

TEST_CASE("a placement is refused outside the def's spans, off whole cells, or on a taken track",
          "[grid_edit][ctl]") {
    helix::PanelWidgetDef def;
    def.id = "probe";
    def.colspan = 2;
    def.rowspan = 2;
    def.max_colspan = 8;
    def.max_rowspan = 4;
    GridLayout occupancy(UiBreakpoint::Medium, {kCols, kRows});
    REQUIRE(occupancy.place({"other", 8, 0, 2, 2}));

    CHECK(helix::placement_refusal(def, occupancy, 0, 0, 8, 4).empty());
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 10, 2).empty()); // past max
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 2, 6).empty());  // past max
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 3, 2).empty());  // half cell
    CHECK(helix::placement_refusal(def, occupancy, 6, 0, 4, 2) ==
          "2x1 at (3, 0) overlaps another widget");
    CHECK(helix::placement_refusal(def, occupancy, 10, 2, 4, 2) ==
          "2x1 at (5, 1) leaves the 6x4 grid");

    def.supports_half_col = true;
    CHECK(helix::placement_refusal(def, occupancy, 0, 0, 3, 2).empty());
    CHECK_FALSE(helix::placement_refusal(def, occupancy, 0, 0, 2, 3).empty()); // rows stay whole
}

// The pure cross-page drag rules: edge push, majority crossing and edge dwell
// (prestonbrown/helixscreen#1638).

using helix::cross_page_edge_zone_px;
using helix::cross_page_note_crossing_flip;

using helix::cross_page_step;
using helix::CrossPageInput;
using helix::CrossPageState;
using helix::CrossPageStep;

namespace {

/// The 800x480 panel's column track (docs/devel/LAYOUT_SYSTEM.md, "Measured grids").
constexpr float TRACK_800x480 = 54.58f;

/// A 700px page frame, off the screen origin so no rule can pass by reading 0
/// for an edge.
constexpr int kFrameX1 = 10;
constexpr int kFrameX2 = 709;

/// A two-track widget, and one wide enough that its leading side crosses a
/// border while the pointer is still clear of the edge zone.
constexpr int kWidgetW = 120;
constexpr int kWideW = 400;

CrossPageInput cross_move(int pointer_x, int widget_left, uint32_t elapsed_ms,
                          int widget_w = kWidgetW) {
    CrossPageInput in;
    in.frame_x1 = kFrameX1;
    in.frame_x2 = kFrameX2;
    in.cell_w = TRACK_800x480;
    in.pointer_x = pointer_x;
    in.widget_left = widget_left;
    in.widget_width = widget_w;
    in.elapsed_ms = elapsed_ms;
    in.page_index = 0;
    in.page_count = 2;
    in.has_next_page_slot = true;
    return in;
}

int zone_px() {
    return cross_page_edge_zone_px(TRACK_800x480);
}

} // namespace

TEST_CASE("a crossing pulled back inside before its flip cancels it",
          "[2070][grid_edit][cross_page]") {
    SECTION("clear of the zones: the cancel comes once, and a new crossing asks again") {
        const int x = kFrameX2 - zone_px() - 20;
        const int crossed_left = kFrameX2 - kWideW / 2 + 30;
        const int inside_left = kFrameX2 - kWideW / 2 - 30;
        CrossPageState state;
        CrossPageStep out = cross_page_step(state, cross_move(x, crossed_left, 33, kWideW));
        REQUIRE(out.flip_dir == 1);
        CHECK(out.flip_delay_ms == helix::kCrossPageCrossingDelayMs);
        CHECK_FALSE(out.cancel_crossing);
        CHECK_FALSE(
            cross_page_step(state, cross_move(x, crossed_left, 33, kWideW)).cancel_crossing);
        out = cross_page_step(state, cross_move(x - 60, inside_left, 33, kWideW));
        CHECK(out.cancel_crossing);
        CHECK(out.flip_dir == 0);
        CHECK_FALSE(
            cross_page_step(state, cross_move(x - 60, inside_left, 33, kWideW)).cancel_crossing);
        out = cross_page_step(state, cross_move(x, crossed_left, 33, kWideW));
        CHECK(out.flip_dir == 1);
        CHECK_FALSE(out.cancel_crossing);
    }

    SECTION("left: the mirror") {
        const int x = kFrameX1 + zone_px() + 20;
        const int crossed_left = kFrameX1 - kWideW / 2 - 30;
        const int inside_left = kFrameX1 - kWideW / 2 + 30;
        CrossPageState state;
        REQUIRE(cross_page_step(state, cross_move(x, crossed_left, 33, kWideW)).flip_dir == -1);
        CHECK(cross_page_step(state, cross_move(x + 60, inside_left, 33, kWideW)).cancel_crossing);
    }

    SECTION("a crossing whose flip already happened has nothing to cancel") {
        const int x = kFrameX2 - zone_px() - 20;
        const int crossed_left = kFrameX2 - kWideW / 2 + 30;
        const int inside_left = kFrameX2 - kWideW / 2 - 30;
        CrossPageState state;
        REQUIRE(cross_page_step(state, cross_move(x, crossed_left, 33, kWideW)).flip_dir == 1);
        cross_page_note_crossing_flip(state);
        CHECK_FALSE(
            cross_page_step(state, cross_move(x - 60, inside_left, 33, kWideW)).cancel_crossing);
    }

    SECTION("in the zone: the cancel frees the zone stay, so the dwell counts again") {
        const int x = kFrameX2 - 20;
        // The pointer alone puts the widget past the line: an immediate crossing.
        const int crossed_left = kFrameX2 - kWidgetW / 2 + 2;
        CrossPageState state;
        CrossPageStep out = cross_page_step(state, cross_move(x, crossed_left, 0));
        REQUIRE(out.flip_dir == 1);
        REQUIRE(out.dwell_dir == 0);
        // Back along the zone, far enough that the push cap leaves the
        // widget's majority inside.
        out = cross_page_step(state, cross_move(x - 10, crossed_left - 30, 0));
        CHECK(out.cancel_crossing);
        CHECK(out.dwell_dir == 1);
        CHECK(out.dwell_changed);
    }
}

TEST_CASE("a crossing that cuts off the dwell flips no later than the dwell would have",
          "[2070][grid_edit][cross_page]") {
    const int x = kFrameX2 - 20;
    // Majority inside and far from the line, so the push takes most of the
    // dwell to carry the widget across.
    const int raw_left = x - 180;
    CrossPageState state;
    REQUIRE(cross_page_step(state, cross_move(x, raw_left, 0)).dwell_dir == 1);
    uint32_t held_ms = 0;
    CrossPageStep out;
    while (held_ms < 2 * helix::kCrossPageDwellMs) {
        held_ms += 33;
        out = cross_page_step(state, cross_move(x, raw_left, 33));
        if (out.flip_dir != 0) {
            break;
        }
    }
    INFO("crossed after " << held_ms << "ms");
    REQUIRE(out.flip_dir == 1);
    REQUIRE(held_ms + helix::kCrossPageCrossingDelayMs > helix::kCrossPageDwellMs);
    REQUIRE(held_ms < helix::kCrossPageDwellMs);
    CHECK(out.flip_delay_ms == helix::kCrossPageDwellMs - held_ms);

    SECTION("a dwell restarted by a zone change gives the crossing no head start") {
        CrossPageState fresh;
        const int mid = (kFrameX1 + kFrameX2) / 2;
        cross_page_step(fresh, cross_move(x, raw_left, 0));
        cross_page_step(fresh, cross_move(x, raw_left, 600));
        cross_page_step(fresh, cross_move(mid, mid - 60, 33));
        // Back in the zone with the pointer alone carrying the widget past the
        // line: the crossing comes on the step the dwell would start.
        const CrossPageStep back =
            cross_page_step(fresh, cross_move(x, kFrameX2 - kWidgetW / 2 + 2, 33));
        CHECK(back.flip_dir == 1);
        CHECK(back.flip_delay_ms == helix::kCrossPageCrossingDelayMs);
    }
}
