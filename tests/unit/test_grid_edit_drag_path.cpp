// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Real drags through GridEditMode's own event handlers: handle_drag_move() reads
// current_metrics() and CellMetrics::gutter itself, and handle_drag_start()
// classifies a gesture from the press origin (#1169).

#include "ui_breakpoint.h"

#include "../test_fixtures.h"
#include "../test_helpers/grid_edit_mode_test_access.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "../test_helpers/scoped_whole_cell_def.h"
#include "config.h"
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

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: a press on an edge resizes, in the interior it drags",
                 "[grid_edit][grid_edit_drag][resize][1169]") {
    // Growing a widget drags away from it, so by the time the drag threshold is crossed the
    // pointer is off the widget: the gesture is classified from where the finger landed.
    const int content_w = 960, content_h = 640;
    const int ncols = GridLayout::get_cols(UiBreakpoint::Medium, content_w, content_h);
    const int nrows = GridLayout::get_rows(UiBreakpoint::Medium, content_w, content_h);
    const struct {
        const char* name;
        bool on_edge;
        GridEditMode::ResizeEdge edge;
    } rows[] = {
        {"on the right edge", true, GridEditMode::ResizeEdge::Right},
        {"in the interior", false, GridEditMode::ResizeEdge::None},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        DragScene scene(test_screen(), std::string("test_grid_edit_guard_") + row.name, content_w,
                        content_h, ncols, nrows, GridLayout::TRACKS_PER_CELL,
                        GridLayout::TRACKS_PER_CELL);
        GridEditMode em;
        scene.enter(em);

        const lv_area_t sel = scene.coords();
        lv_point_t origin = center_of(sel);
        if (row.on_edge) {
            origin.x = sel.x2 - 5;
        }
        REQUIRE(em.detect_resize_edge(origin.x, origin.y, sel) == row.edge);

        ScopedPointerIndev indev;
        press_and_rest(indev, origin);
        const int far_x = sel.x2 + 40;
        indev.send(far_x, origin.y, LV_INDEV_STATE_PRESSED);

        CHECK(GridEditModeTestAccess::resizing(em) == row.on_edge);
        CHECK(GridEditModeTestAccess::resize_edge(em) == row.edge);
        CHECK(GridEditModeTestAccess::dragging(em) == !row.on_edge);
        CHECK((GridEditModeTestAccess::resize_preview(em) != nullptr) == row.on_edge);

        indev.send(far_x, origin.y, LV_INDEV_STATE_RELEASED);
        em.exit();
        lv_obj_delete(scene.container);
    }
}
