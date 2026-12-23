// SPDX-License-Identifier: GPL-3.0-or-later

// How much of the screen each edit-mode step repaints. A slow panel renders about a
// millisecond per thousand pixels, so a step that invalidates a widget-sized box every
// pointer move drags at a few frames a second.

#include "../test_fixtures.h"
#include "../test_helpers/grid_edit_mode_test_access.h"
#include "../test_helpers/grid_edit_scene.h"
#include "../test_helpers/scoped_whole_cell_def.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/lv_obj_private.h"        // scr_layout_inv is private state
#include "display/lv_display_private.h" // inv_areas / inv_p are private state
#include "grid_edit_mode.h"
#include "panel_widget_registry.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Render whatever is pending, so the next step's invalidation starts from none.
void flush_invalidation() {
    lv_display_t* disp = lv_display_get_default();
    lv_refr_now(disp);
    REQUIRE(disp->inv_p == 0);
}

/// Pixels the display has queued for repaint since the last render, after a
/// layout pass turns pending position changes into invalidations.
int32_t invalidated_px() {
    lv_display_t* disp = lv_display_get_default();
    lv_obj_update_layout(lv_display_get_screen_active(disp));
    lv_obj_update_layout(lv_display_get_layer_top(disp));
    int32_t px = 0;
    for (uint32_t i = 0; i < disp->inv_p; ++i) {
        if (!disp->inv_area_joined[i]) {
            px += lv_area_get_size(&disp->inv_areas[i]);
        }
    }
    return px;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: selecting, resizing, snapping and dropping in place repaint less "
                 "than the page",
                 "[grid_edit][grid_edit_redraw]") {
    // Snapping like no selection, so selecting the widget keeps the drawn lattice.
    ScopedWholeCellDef whole_cell("temperature");
    GridEditScene scene(test_screen(), "test_grid_edit_redraw_steps");
    GridEditMode em;
    em.enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex));
    lv_obj_t* screen = lv_obj_get_screen(scene.container);
    const int32_t page_px = lv_area_get_size(&scene.container->coords);
    // The lattice is drawn by the shield: objects for its hundred-odd dots take ~200 ms on a
    // slow board.
    REQUIRE(GridEditModeTestAccess::drawn_dot_count(em) > 1);
    CHECK(lv_obj_get_child_count(GridEditModeTestAccess::shield(em)) <= 1); // delete-page button
    flush_invalidation();
    REQUIRE_FALSE(screen->scr_layout_inv);

    // A forced layout pass lays out the whole screen (~50 ms on a slow board), so the chrome is
    // placed from known coordinates and layout waits for the next refresh.
    em.select_widget(scene.widget);
    CHECK(screen->scr_layout_inv);
    CHECK(invalidated_px() < page_px / 2);

    constexpr int SPAN = GridEditScene::kColspan;
    constexpr int W = 260;
    constexpr int H = 150;
    GridEditModeTestAccess::make_resize_preview(em, 0, 0, 200, H);
    GridEditModeTestAccess::update_snap_preview(em, 0, 0, SPAN, SPAN, true);
    lv_obj_t* preview = GridEditModeTestAccess::snap_preview(em);
    REQUIRE(preview != nullptr);
    flush_invalidation();

    // The outline's right edge follows the pointer outward. A preview inside the page would
    // dirty its grid, and a box outline would repaint more than W*H.
    GridEditModeTestAccess::make_resize_preview(em, 0, 0, W, H);
    CHECK_FALSE(screen->scr_layout_inv);
    int32_t repainted = invalidated_px();
    CHECK(repainted > 0);
    CHECK(repainted < W * H / 8);
    flush_invalidation();

    // A new cell moves the same bars and repaints their strips, not the cell they outline.
    const helix::CellMetrics m = GridEditModeTestAccess::cell_metrics(em);
    GridEditModeTestAccess::update_snap_preview(em, SPAN, 0, SPAN, SPAN, false);
    CHECK_FALSE(screen->scr_layout_inv);
    CHECK(GridEditModeTestAccess::snap_preview(em) == preview);
    repainted = invalidated_px();
    CHECK(repainted > 0);
    CHECK(repainted < static_cast<int>(grid_track_extent(m.cell_w, m.gutter, SPAN)) *
                          static_cast<int>(grid_track_extent(m.cell_h, m.gutter, SPAN)));
    flush_invalidation();

    // A step whose pointer stays inside the same snapped cell.
    GridEditModeTestAccess::update_snap_preview(em, SPAN, 0, SPAN, SPAN, false);
    CHECK(invalidated_px() == 0);

    GridEditModeTestAccess::reselect_in_place(em, scene.widget);
    REQUIRE(em.selected_widget() == scene.widget);
    CHECK(invalidated_px() < page_px / 2);

    em.exit();
    process_lvgl(50);
    lv_obj_delete(scene.container);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: a dragged widget rides the top layer until settle, exit or rebuild",
                 "[grid_edit][grid_edit_redraw]") {
    enum class End { Settle, Exit, Rebuild };
    for (End end : {End::Settle, End::Exit, End::Rebuild}) {
        CAPTURE(static_cast<int>(end));
        GridEditScene scene(test_screen(), "test_grid_edit_redraw_drag");
        GridEditMode em;
        em.enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex));
        em.select_widget(scene.widget);
        lv_obj_t* overlay = GridEditModeTestAccess::selection_overlay(em);
        REQUIRE(overlay != nullptr);
        lv_obj_update_layout(scene.container);
        lv_area_t before;
        lv_obj_get_coords(scene.widget, &before);
        const int32_t index_before = lv_obj_get_index(scene.widget);

        GridEditModeTestAccess::lift_dragged_widget(em);
        lv_obj_t* layer = lv_display_get_layer_top(lv_obj_get_display(scene.container));
        REQUIRE(lv_obj_get_parent(scene.widget) == layer);
        CHECK(lv_obj_get_parent(overlay) == layer);

        if (end == End::Settle) {
            flush_invalidation();
            lv_obj_t* screen = lv_obj_get_screen(scene.container);
            REQUIRE_FALSE(screen->scr_layout_inv);
            // Each pointer move runs this: inside the page it would lay out the whole screen.
            const lv_point_t to = {before.x1 + 37, before.y1 + 21};
            GridEditModeTestAccess::place_dragged_widget(em, to);
            CHECK_FALSE(screen->scr_layout_inv);
            lv_obj_update_layout(layer);
            lv_area_t moved;
            lv_area_t overlay_area;
            lv_obj_get_coords(scene.widget, &moved);
            lv_obj_get_coords(overlay, &overlay_area);
            CHECK(moved.x1 == to.x);
            CHECK(moved.y1 == to.y);
            CHECK(lv_area_get_width(&moved) == lv_area_get_width(&before));
            CHECK(lv_area_get_height(&moved) == lv_area_get_height(&before));
            CHECK(overlay_area.x1 == moved.x1);
            CHECK(overlay_area.y1 == moved.y1);

            // Settling returns it to the page, below the shield, in its cell.
            GridEditModeTestAccess::settle_dragged_widget(em);
            REQUIRE(lv_obj_get_parent(scene.widget) == scene.container);
            CHECK(lv_obj_get_index(scene.widget) <
                  lv_obj_get_index(GridEditModeTestAccess::shield(em)));
            CHECK(lv_obj_get_index(scene.widget) == index_before);
            CHECK_FALSE(lv_obj_is_floating(scene.widget));
            lv_obj_update_layout(scene.container);
            lv_area_t after;
            lv_obj_get_coords(scene.widget, &after);
            CHECK(after.x1 == before.x1);
            CHECK(after.y1 == before.y1);
            CHECK(lv_area_get_width(&after) == lv_area_get_width(&before));
        } else if (end == End::Exit) {
            em.exit();
            CHECK(lv_obj_get_parent(scene.widget) == scene.container);
            CHECK_FALSE(lv_obj_is_floating(scene.widget));
        } else {
            // The owner rebuilds its pages and forgets them first.
            em.forget_scope();
            process_lvgl(50);
            CHECK_FALSE(helix::test::widget_in_tree(scene.widget));
        }

        em.exit();
        process_lvgl(50);
        lv_obj_delete(scene.container);
    }
}

namespace {

/// Screen coords of @p obj after a layout pass.
lv_area_t coords_of(lv_obj_t* obj) {
    lv_obj_update_layout(lv_obj_get_screen(obj));
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "GridEditMode: the event shield takes every touch over the page",
                 "[grid_edit][grid_edit_redraw][edit-chrome]") {
    GridEditScene scene(test_screen(), "test_grid_edit_redraw_shield");
    GridEditMode em;
    em.enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex));
    lv_obj_t* shield = GridEditModeTestAccess::shield(em);
    REQUIRE(shield != nullptr);
    CHECK(lv_obj_is_clickable(shield));
    CHECK(lv_obj_is_event_bubble(shield));
    CHECK(lv_obj_is_floating(shield));
    CHECK_FALSE(lv_obj_is_scrollable(shield));
    CHECK(lv_obj_get_style_bg_opa(shield, LV_PART_MAIN) == LV_OPA_TRANSP);

    // A press on the tile lands on the shield, not the tile beneath it.
    const lv_area_t tile = coords_of(scene.widget);
    lv_point_t p{(tile.x1 + tile.x2) / 2, (tile.y1 + tile.y2) / 2};
    CHECK(lv_indev_search_obj(lv_screen_active(), &p) == shield);

    em.exit();
    process_lvgl(50);
    lv_obj_delete(scene.container);
}
