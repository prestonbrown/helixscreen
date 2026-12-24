// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"

#include "../test_fixtures.h"
#include "../test_helpers/grid_edit_mode_test_access.h"
#include "../test_helpers/grid_edit_scene.h"
#include "../test_helpers/scoped_animations_enabled.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "../test_helpers/scoped_whole_cell_def.h"
#include "../test_helpers/widget_in_tree.h"
#include "../ui_test_utils.h"
#include "config.h"
#include "core/lv_obj_private.h"        // scr_layout_inv is private state
#include "display/lv_display_private.h" // inv_areas / inv_p are private state
#include "display_settings_manager.h"
#include "grid_edit_mode.h"
#include "grid_edit_press_motion.h"
#include "grid_layout.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "tap_lockout.h"
#include "theme_manager.h"

#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// How much of the screen each edit-mode step repaints. A slow panel renders about a
// millisecond per thousand pixels, so a step that invalidates a widget-sized box every
// pointer move drags at a few frames a second.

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

// The edit-mode selection's actions: the tile callout's rows and the navbar's delete-page
// request.

namespace {

/// A PanelWidget that advertises edit-mode configuration, so the callout
/// offers its Configure row.
class ConfigurableWidget : public PanelWidget {
  public:
    ConfigurableWidget() : PanelWidget("temperature") {}
    void attach(lv_obj_t*, lv_obj_t*) override {}
    void detach() override {}
    bool has_edit_configure() const override {
        return true;
    }
    /// Counts the Configure row's taps; false asks for no rebuild.
    bool on_edit_configure() override {
        ++configure_calls;
        return false;
    }
    int configure_calls = 0;
};

lv_point_t centre_of(lv_obj_t* obj) {
    lv_obj_update_layout(obj);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    lv_point_t c{(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
    REQUIRE(lv_indev_search_obj(lv_screen_active(), &c) == obj);
    return c;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "tile callout rows: only a tap past the lockout that lifts on the row acts",
                 "[grid_edit][edit-callout]") {
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/tile_edit_callout.xml") == LV_RESULT_OK);
    GridEditScene scene(test_screen(), "test_tile_callout_rows");
    ConfigurableWidget pw;
    lv_obj_set_user_data(scene.widget, &pw);
    GridEditMode em;
    em.set_rebuild_callback([]() {});
    REQUIRE(em.enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex)));
    em.select_widget(scene.widget);
    em.open_tile_callout();
    REQUIRE(em.is_callout_open());
    lv_obj_t* configure = lv_obj_find_by_name(lv_screen_active(), "tile_callout_configure");
    REQUIRE(configure != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(configure));
    process_lvgl(20); // the card's first frame starts the lockout

    helix_test::ScopedPointerIndev pointer;
    const lv_point_t c = centre_of(configure);
    // A double tap's second press, inside the lockout, lifting after it.
    pointer.press(c.x, c.y);
    lv_tick_inc(helix::ui::TapLockout::kDefaultMs);
    pointer.release(c.x, c.y);
    CHECK(pw.configure_calls == 0);
    REQUIRE(em.is_callout_open());

    // A press that slides off the row before it lifts.
    pointer.press(c.x, c.y);
    pointer.move(c.x, c.y + 200);
    pointer.release(c.x, c.y + 200);
    CHECK(pw.configure_calls == 0);
    REQUIRE(em.is_callout_open());

    // A tap.
    pointer.press(c.x, c.y);
    pointer.release(c.x, c.y);
    CHECK(pw.configure_calls == 1);
    CHECK_FALSE(em.is_callout_open());
    CHECK(em.selected_widget() == scene.widget);

    // A click with no input device behind it (helix-screen ctl) is no finger
    // under a new card, so the lockout does not hold it back.
    process_lvgl(50);
    em.open_tile_callout();
    REQUIRE(em.is_callout_open());
    lv_obj_t* remove = lv_obj_find_by_name(lv_screen_active(), "tile_callout_remove");
    REQUIRE(remove != nullptr);
    lv_obj_send_event(remove, LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(scene.config->is_placed("temperature"));

    em.exit();
    lv_obj_set_user_data(scene.widget, nullptr);
    process_lvgl(50);
    process_lvgl(50);
    lv_obj_delete(scene.container);
}

TEST_CASE_METHOD(XMLTestFixture, "the navbar's delete-page request acts only on a deletable page",
                 "[grid_edit][edit-chrome][2023]") {
    GridEditScene scene(test_screen(), "test_delete_page_request");
    GridEditMode em;
    int delete_page_calls = 0;
    em.set_delete_page_callback([&]() { ++delete_page_calls; });

    // Outside a session nothing is offered and a request does nothing.
    em.request_delete_page();
    CHECK(delete_page_calls == 0);

    em.enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex));
    REQUIRE(helix::delete_page_offered());
    em.request_delete_page();
    CHECK(delete_page_calls == 1);

    em.exit();
    CHECK_FALSE(helix::delete_page_offered());
    em.request_delete_page();
    CHECK(delete_page_calls == 1);

    // The main page is never deletable.
    REQUIRE(scene.config->main_page_index() == 0);
    em.enter(scene.container, scene.config, 0);
    CHECK_FALSE(helix::delete_page_offered());
    em.request_delete_page();
    CHECK(delete_page_calls == 1);
    em.exit();
    process_lvgl(50);
    lv_obj_delete(scene.container);
}

// The lifetime of GridEditMode's resize snap animation: commit_resize_with_snap() animates
// the resize preview into its grid slot over 150ms and rebuilds the panel on completion.
// Nothing that ends it early may leave it running against memory that is gone. These assert
// on the animation's presence in LVGL's own list rather than on any internal flag.

namespace {

/// Put `em` into the exact state commit_resize_with_snap() runs from and
/// return the preview widget the snap animation will drive. Stops short of the
/// commit so a test can take its animation-count baseline with everything else
/// (notably select_widget()'s infinite selection pulse) already running.
lv_obj_t* arm_resize(GridEditMode& em, GridEditScene& scene) {
    em.enter(scene.container, scene.config, static_cast<int>(GridEditScene::kPageIndex));
    em.select_widget(scene.widget);
    REQUIRE(em.selected_widget() == scene.widget);

    GridEditModeTestAccess::make_resize_preview(em, 0, 0, 40, 40);
    lv_obj_t* preview = GridEditModeTestAccess::resize_preview(em);
    REQUIRE(preview != nullptr);
    return preview;
}

/// Run the commit that starts the snap animation. It hands the preview over to
/// the animation and nulls resize_outline_, which is asserted here so that a
/// refactor which stops doing so cannot quietly make these tests vacuous.
void commit_snap_resize(GridEditMode& em) {
    // Grow the widget by one whole cell — any changed span reaches the animated
    // branch; the specific geometry is not what these tests are about. Whole
    // cells rather than one track because "temperature" does not declare
    // supports_half_col, so an odd track count is not a size it can hold.
    GridEditMode::ResizeResult result{0, 0, GridEditScene::kColspan + GridLayout::TRACKS_PER_CELL,
                                      GridEditScene::kRowspan};
    GridEditModeTestAccess::commit_resize(em, result);
    REQUIRE(GridEditModeTestAccess::resize_preview(em) == nullptr);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: the snap animation is cancelled when its target goes away",
                 "[grid_edit][grid_edit_snap_anim]") {
    helix::ui::ScopedAnimationsEnabled animations_on;
    REQUIRE(DisplaySettingsManager::instance().get_animations_enabled());

    GridEditScene scene(test_screen(), "test_grid_edit_snap_anim");
    std::optional<GridEditMode> em;
    em.emplace();
    bool rebuilt = false;
    em->set_rebuild_callback([&rebuilt]() { rebuilt = true; });

    lv_obj_t* preview = arm_resize(*em, scene);
    lv_obj_t* other_bar = GridEditModeTestAccess::resize_outline(*em)[2];
    REQUIRE(other_bar != nullptr);
    REQUIRE(other_bar != preview);
    // Deltas, not absolutes: select_widget()'s selection pulse repeats forever and other tests
    // in this binary leave their own animations behind.
    const uint16_t anims_before = lv_anim_count_running();
    commit_snap_resize(*em);
    REQUIRE(lv_anim_count_running() == static_cast<uint16_t>(anims_before + 1));
    // The animation is keyed on the widget it mutates: lv_obj_destructor sweeps by
    // `var == obj`, so any other key survives its target and writes into freed memory.
    REQUIRE(lv_anim_get(preview, nullptr) != nullptr);

    bool preview_died = false;
    SECTION("the preview widget dies") {
        preview_died = true;
        lv_obj_delete(preview);
    }
    SECTION("a bar that is not the animation's var dies first") {
        // The exec callback writes every bar.
        lv_obj_delete(other_bar);
    }
    SECTION("exit() nulls config_, which the completion callback dereferences") {
        em->exit();
    }
    SECTION("destruction: the completion callback holds a raw GridEditMode*") {
        // Application::shutdown() reaches lv_anim_delete_all() only after m_panels.reset().
        em.reset();
    }

    CHECK(lv_anim_get(preview, nullptr) == nullptr);
    CHECK(lv_anim_count_running() == anims_before);
    // Past the 150ms duration, where a survivor would complete and rebuild.
    process_lvgl(300);
    // exit() rebuilds on its own, so only the dead preview shows a suppressed completion.
    if (preview_died)
        CHECK_FALSE(rebuilt);

    if (em) {
        em->exit();
        process_lvgl(50);
    }
    lv_obj_delete(scene.container);
}

TEST_CASE_METHOD(XMLTestFixture,
                 "GridEditMode: a page switch that stops the snap leaves the rebuild to exit",
                 "[grid_edit][grid_edit_snap_anim]") {
    helix::ui::ScopedAnimationsEnabled animations_on;
    GridEditScene scene(test_screen(), "test_grid_edit_snap_anim_switch");
    lv_obj_t* other_page = lv_obj_create(test_screen());

    GridEditMode em;
    int rebuilds = 0;
    em.set_rebuild_callback([&rebuilds]() { ++rebuilds; });
    arm_resize(em, scene);
    commit_snap_resize(em);
    REQUIRE(GridEditModeTestAccess::snap_animating(em));

    // The switch lays the widget out at its new cell but cannot rebuild its
    // content for the new span; leaving edit mode does.
    em.switch_page(other_page, 0);
    REQUIRE_FALSE(GridEditModeTestAccess::snap_animating(em));
    process_lvgl(50);
    REQUIRE(rebuilds == 0);
    em.exit();
    process_lvgl(50);
    CHECK(rebuilds == 1);

    lv_obj_delete(other_page);
    lv_obj_delete(scene.container);
}

// The pure swipe-or-grab rule for an edit-mode press on a widget, and
// the pointer history it reads, against touch traces recorded on a tablet.

using helix::decide_press_motion;
using helix::kFlickLiftWindowMs;
using helix::kPressStillRadiusMm;
using helix::PressMotion;

using helix::PressMotionTracker;

namespace {

/// 160 DPI: the density UI pixels are authored at, and the traces' display's.
constexpr double kRefPxPerMm = 160.0 / 25.4;

/// One touch read: ms after press-down, and offset from the press-down point.
struct TraceSample {
    uint32_t ms;
    int dx;
    int dy;
};

struct Trace {
    const char* name;
    std::vector<TraceSample> samples; ///< Press-down at +0:0,0 first
};

/// Flicks on the AMS and temperature graph tiles of a Fire HD 10 at 160 LVGL
/// DPI, as its decision log printed them: each rests on the tile, then crosses
/// the 12 px threshold in one 30 Hz read.
const std::vector<Trace>& recorded_flicks() {
    static const std::vector<Trace> flicks = {
        {"right, after 38 ms at rest", {{0, 0, 0}, {0, 0, 1}, {5, 0, 1}, {38, 0, 1}, {71, 23, -7}}},
        {"left, easing off the rest",
         {{0, 0, 0},
          {0, 0, 0},
          {5, 0, 0},
          {36, -4, -2},
          {36, -3, -2},
          {41, -3, -2},
          {57, -18, -7}}},
        {"graph, left and up", {{0, 0, 0}, {0, 0, 0}, {6, 0, 0}, {36, -22, -12}}},
        {"graph, down and left",
         {{0, 0, 0}, {1, 0, 0}, {6, 0, 0}, {35, 0, 0}, {40, 0, 0}, {70, -13, 29}}},
    };
    return flicks;
}

constexpr uint32_t kDown = 10000; ///< Press-down tick for every replay

PressMotionTracker replay(const std::vector<TraceSample>& samples) {
    PressMotionTracker t;
    t.reset(500, 300, kDown, kPressStillRadiusMm * kRefPxPerMm);
    for (size_t i = 1; i < samples.size(); ++i) {
        t.add(500 + samples[i].dx, 300 + samples[i].dy, kDown + samples[i].ms);
    }
    return t;
}

} // namespace

TEST_CASE("press motion: a recorded flick swipes on its lift, and grabs when held",
          "[grid_edit][press_motion]") {
    for (const Trace& flick : recorded_flicks()) {
        INFO(flick.name);
        const PressMotionTracker t = replay(flick.samples);
        const uint32_t last = kDown + flick.samples.back().ms;
        auto decide = [&](uint32_t at, bool released) {
            return decide_press_motion(t.input(at, kRefPxPerMm, released));
        };
        // Down at its last read: the speed at the threshold crossing decides nothing.
        CHECK(decide(last, false) == PressMotion::Pending);
        // Lifted one read later, where a flick's lift lands.
        CHECK(decide(last + 33, true) == PressMotion::Swipe);
        const uint32_t open = t.motion_start_tick();
        CHECK(decide(open + kFlickLiftWindowMs - 1, false) == PressMotion::Pending);
        CHECK(decide(open + kFlickLiftWindowMs, false) == PressMotion::Grab);
    }
}
