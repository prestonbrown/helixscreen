// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/draw_buf_alloc_spy.h"
#include "../test_helpers/scoped_toolhead_style.h"
#include "../ui_test_utils.h"
#include "ams_types.h"
#include "filament_tube_stroker.h"
#include "lvgl/lvgl.h"
#include "settings_manager.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"
#include "theme_manager.h"

#include <cstddef>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// A real tap on a PARALLEL path canvas reaches the toolhead callback
//        only on a drawn head glyph, and the slot callback on its tube.
//
// Taps go through LVGL's input pipeline (UITest::click_at), so the routing in
// the canvas's click handler is what is under test, at points taken from the
// geometry the canvas draws from.

using namespace helix::ui::fpath;

namespace {

struct Taps {
    std::vector<int> toolheads;
    std::vector<int> slots;
};

void on_toolhead(int slot, void* user_data) {
    static_cast<Taps*>(user_data)->toolheads.push_back(slot);
}
void on_slot(int slot, void* user_data) {
    static_cast<Taps*>(user_data)->slots.push_back(slot);
}

struct ParallelTapFixture : public LVGLTestFixture {
    ParallelTapFixture() {
        UITest::init(test_screen());
        canvas = ui_filament_path_canvas_create(test_screen());
        lv_obj_set_pos(canvas, 0, 0);
        lv_obj_set_size(canvas, 400, 400);
        ui_filament_path_canvas_set_slot_count(canvas, 4);
        ui_filament_path_canvas_set_slot_width(canvas, 100);
        ui_filament_path_canvas_set_slot_overlap(canvas, 0);
        ui_filament_path_canvas_set_topology(canvas,
                                             static_cast<int>(helix::PathTopology::PARALLEL));
        ui_filament_path_canvas_set_slot_callback(canvas, on_slot, &taps);
        lv_obj_update_layout(test_screen());
        process_lvgl(120);
    }
    ~ParallelTapFixture() override {
        lv_obj_delete(canvas);
        UITest::cleanup();
    }

    void tap(int32_t x, int32_t y) {
        REQUIRE(UITest::click_at(x, y));
        process_lvgl(20);
    }

    lv_obj_t* canvas = nullptr;
    Taps taps;
};

} // namespace

using helix::test::ScopedToolheadStyle;

TEST_CASE_METHOD(ParallelTapFixture, "PARALLEL canvas: a head tap reaches the toolhead callback",
                 "[filament-path][hit_test][toolhead_tap]") {
    const auto style = GENERATE(
        helix::ToolheadStyle::DEFAULT, helix::ToolheadStyle::A4T, helix::ToolheadStyle::ANTHEAD,
        helix::ToolheadStyle::JABBERWOCKY, helix::ToolheadStyle::STEALTHBURNER,
        helix::ToolheadStyle::CREALITY_K1, helix::ToolheadStyle::CREALITY_K2);
    ScopedToolheadStyle scoped(style);
    CAPTURE(static_cast<int>(style));
    helix::ui::filament_path_canvas_set_toolhead_callback(canvas, on_toolhead, &taps);
    process_lvgl(60);

    const FilamentPathData* d = get_data(canvas);
    const BaseGeometry g = compute_base_geometry(canvas, d);
    const ParallelRows rows = parallel_rows(*d, g);
    const int32_t x = g.slot_x[1];
    const helix::ui::GlyphBounds head =
        toolhead_glyph_bounds(x + path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).dx,
                              rows.toolhead_y, rows.tool_scale);
    REQUIRE(head.top > rows.sensor_y);

    SECTION("the glyph's middle") {
        tap(x, (head.top + head.bottom) / 2);
        CHECK(taps.toolheads == std::vector<int>{1});
        CHECK(taps.slots.empty());
    }
    SECTION("the glyph's top row") {
        tap(x, head.top);
        CHECK(taps.toolheads == std::vector<int>{1});
    }
    SECTION("the tube one pixel above the glyph is the lane's") {
        tap(x, head.top - 1);
        CHECK(taps.toolheads.empty());
        CHECK(taps.slots == std::vector<int>{1});
    }
    SECTION("the tube between the sensor and the glyph is the lane's") {
        tap(x, (rows.sensor_y + head.top) / 2);
        CHECK(taps.toolheads.empty());
        CHECK(taps.slots == std::vector<int>{1});
    }
    SECTION("the glyph's side edges") {
        tap(head.left, (head.top + head.bottom) / 2);
        tap(head.right, (head.top + head.bottom) / 2);
        CHECK(taps.toolheads == std::vector<int>{1, 1});
    }
    SECTION("the tube above the sensor reaches the slot callback") {
        tap(x, rows.sensor_y - 2);
        CHECK(taps.toolheads.empty());
        CHECK(taps.slots == std::vector<int>{1});
    }
}

TEST_CASE_METHOD(ParallelTapFixture,
                 "PARALLEL canvas: with no toolhead callback a head tap reaches the slot callback",
                 "[filament-path][hit_test][toolhead_tap]") {
    const FilamentPathData* d = get_data(canvas);
    const BaseGeometry g = compute_base_geometry(canvas, d);
    const ParallelRows rows = parallel_rows(*d, g);
    const helix::ui::GlyphBounds head =
        toolhead_glyph_bounds(g.slot_x[2], rows.toolhead_y, rows.tool_scale);
    tap(g.slot_x[2], (head.top + head.bottom) / 2);
    CHECK(taps.slots == std::vector<int>{2});
}

TEST_CASE_METHOD(LVGLTestFixture, "HUB canvas: a tap on a faulted toolhead asks with no slot",
                 "[filament-path][hit_test][toolhead_strand]") {
    UITest::init(test_screen());
    lv_obj_t* canvas = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_pos(canvas, 0, 0);
    lv_obj_set_size(canvas, 400, 400);
    ui_filament_path_canvas_set_slot_count(canvas, 4);
    ui_filament_path_canvas_set_slot_width(canvas, 100);
    ui_filament_path_canvas_set_topology(canvas, static_cast<int>(helix::PathTopology::HUB));
    Taps taps;
    helix::ui::filament_path_canvas_set_toolhead_callback(canvas, on_toolhead, &taps);
    ui_filament_path_canvas_set_toolhead_sensor(canvas, true, true);
    lv_obj_update_layout(test_screen());
    process_lvgl(60);
    lv_area_t head;
    REQUIRE(ui_filament_path_canvas_get_toolhead_box(canvas, &head));
    const auto tap_head = [&] {
        REQUIRE(UITest::click_at((head.x1 + head.x2) / 2, (head.y1 + head.y2) / 2));
        process_lvgl(20);
    };

    SECTION("the strand faulted at the toolhead: the callback, slot -1") {
        ui_filament_path_canvas_set_error_segment(canvas,
                                                  static_cast<int>(helix::PathSegment::TOOLHEAD));
        tap_head();
        CHECK(taps.toolheads == std::vector<int>{-1});
    }
    SECTION("no fault: the head is not a target") {
        tap_head();
        CHECK(taps.toolheads.empty());
    }
    lv_obj_delete(canvas);
    UITest::cleanup();
}

// The path canvas buffer: one allocation per open, never two live at once,
//        and never a stale buffer drawn at the wrong scale.
//
// The canvas holds an ARGB8888 buffer the size of the widget plus its top
// overhang, which is 646 KB on the AMS panel. On the ESP32 that block comes out
// of a fragmented PSRAM heap, so the number of allocations per open, and how many
// are live at once, decide whether the open succeeds.

namespace {

size_t argb_bytes(int32_t w, int32_t h) {
    return lv_draw_buf_width_to_stride(w, LV_COLOR_FORMAT_ARGB8888) * h;
}

} // namespace

// An AMS open sizes the path canvas twice: once to the column it has before the slots exist,
// then to the column the slots leave it. A buffer is reused where the new size fits, and freed
// before the next one is allocated where it does not.
TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: a resize never has two buffers live at once",
                 "[filament_path][canvas_buffer]") {
    const struct {
        const char* name;
        int32_t w, h;
        int allocations;
        int32_t peak_w, peak_h;
    } rows[] = {
        {"fits the first buffer", 454, 318, 1, 454, 368},
        {"outgrows it", 300, 200, 2, 470, 344},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        BufAllocSpy spy;
        lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
        REQUIRE(path != nullptr);
        lv_obj_set_size(path, row.w, row.h);
        lv_obj_update_layout(path);
        process_lvgl(60);
        lv_obj_set_size(path, 470, 294);
        lv_obj_update_layout(path);
        process_lvgl(60);

        auto* data = helix::ui::fpath::get_data(path);
        REQUIRE(data != nullptr);
        REQUIRE(data->layers.overlay_buf != nullptr);
        CHECK(data->layers.overlay_buf->header.w == 470);
        CHECK(data->layers.overlay_buf->header.h == 344);
        CHECK(spy.allocations == row.allocations);
        CHECK(spy.peak_bytes <= argb_bytes(row.peak_w, row.peak_h));

        lv_obj_delete(path);
        process_lvgl(30);
        CHECK(spy.live_bytes == 0);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: a growth the heap cannot fit draws nothing",
                 "[filament_path][canvas_buffer]") {
    BufAllocSpy spy;
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    lv_obj_set_size(path, 300, 200);
    lv_obj_update_layout(path);
    process_lvgl(60);

    auto* data = helix::ui::fpath::get_data(path);
    REQUIRE(data != nullptr);
    REQUIRE(data->layers.overlay_buf != nullptr);
    REQUIRE(data->layers.overlay_buf->header.w == 300);

    // Too big to reshape into, and the heap refuses it.
    spy.refuse_big = true;
    lv_obj_set_size(path, 470, 294);
    lv_obj_update_layout(path);
    process_lvgl(60);

    // The 300-wide buffer is gone, not left drawing a topology scaled for 300.
    CHECK(data->layers.overlay_buf == nullptr);
    lv_draw_buf_t* shown = lv_canvas_get_draw_buf(data->layers.overlay_canvas);
    REQUIRE(shown != nullptr);
    CHECK(shown->header.w <= 1);

    // Retries are bounded: a heap that never frees stops being asked.
    const int after_first = spy.attempts;
    process_lvgl(30000);
    CHECK(spy.attempts > after_first);
    CHECK(spy.attempts - after_first <= 5);

    // Memory comes back and a new layout pass asks again: the canvas recovers.
    spy.refuse_big = false;
    ui_filament_path_canvas_set_slot_count(path, 5);
    process_lvgl(60);
    REQUIRE(data->layers.overlay_buf != nullptr);
    CHECK(data->layers.overlay_buf->header.w == 470);
    CHECK(data->layers.overlay_buf->header.h == 344);

    lv_obj_delete(path);
    process_lvgl(30);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: deleting the widget drops a pending retry",
                 "[filament_path][canvas_buffer]") {
    BufAllocSpy spy;
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);

    spy.refuse_big = true;
    lv_obj_set_size(path, 470, 294);
    lv_obj_update_layout(path);
    process_lvgl(60);
    auto* data = helix::ui::fpath::get_data(path);
    REQUIRE(data != nullptr);
    REQUIRE(data->layers.alloc_retry_timer.pending());

    const int attempts = spy.attempts;
    lv_obj_delete(path);
    process_lvgl(3000);

    CHECK(spy.attempts == attempts);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: upstream caption set, read and cleared",
                 "[filament_path][upstream]") {
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    const auto read = [&](int slot) {
        char buf[64];
        ui_filament_path_canvas_get_slot_upstream(path, slot, buf, sizeof(buf));
        return std::string(buf);
    };

    ui_filament_path_canvas_set_slot_upstream(path, 0, "ACE 2 \xc2\xb7 3");
    CHECK(read(0) == "ACE 2 \xc2\xb7 3");
    CHECK(read(1).empty());
    ui_filament_path_canvas_set_slot_upstream(path, 0, nullptr);
    CHECK(read(0).empty());

    // 24 bytes of store: 23 characters and the terminator.
    ui_filament_path_canvas_set_slot_upstream(path, 2, "0123456789012345678901234567890123456789");
    CHECK(read(2) == "01234567890123456789012");

    for (const int slot : {helix::kAmsMaxSlots, -1}) {
        CAPTURE(slot);
        ui_filament_path_canvas_set_slot_upstream(path, slot, "X");
        CHECK(read(slot).empty());
    }
}

// A live filament_path_canvas follows a theme or dark-mode switch.
//
// The canvas paints its tubes into a cached child canvas, so a switch must both
// re-read the theme colors and repaint that cache; neither happens through a
// setter.

TEST_CASE_METHOD(XMLTestFixture, "FilamentPath: a dark-mode switch repaints in the new colors",
                 "[filament_path][theme]") {
    lv_obj_t* path = ui_filament_path_canvas_create(test_screen());
    REQUIRE(path != nullptr);
    lv_obj_set_size(path, 400, 200);
    lv_obj_update_layout(test_screen());
    process_lvgl(100);

    auto* data = helix::ui::fpath::get_data(path);
    REQUIRE(data != nullptr);
    const int painted = data->layers.render_count;
    REQUIRE(painted >= 1);
    const lv_color_t old_accent = data->theme.color_accent;
    const lv_color_t old_idle = data->theme.color_idle;
    REQUIRE(lv_color_eq(old_accent, helix::ui::tube_accent()));

    theme_manager_toggle_dark_mode();
    const bool dark = theme_manager_is_dark_mode();
    const lv_color_t new_idle =
        theme_manager_get_color(dark ? "filament_idle_dark" : "filament_idle_light");
    REQUIRE_FALSE(lv_color_eq(old_accent, helix::ui::tube_accent()));
    REQUIRE_FALSE(lv_color_eq(old_idle, new_idle));
    // The switch invalidated the screen; draw that frame, then let the
    // repaint it scheduled run.
    lv_refr_now(nullptr);
    process_lvgl(100);

    CHECK(lv_color_eq(data->theme.color_accent, helix::ui::tube_accent()));
    CHECK(lv_color_eq(data->theme.color_idle, new_idle));
    CHECK(lv_color_eq(data->theme.color_text, theme_manager_get_color("text")));
    // The cached tubes are repainted once, with nothing but the switch to prompt it.
    CHECK(data->layers.render_count == painted + 1);

    // A frame with no switch neither re-reads nor repaints.
    lv_obj_invalidate(path);
    lv_refr_now(nullptr);
    process_lvgl(100);
    CHECK(data->layers.render_count == painted + 1);

    theme_manager_toggle_dark_mode();
    process_lvgl(20);
    lv_obj_delete(path);
    process_lvgl(10);
}

// Rendering guards for the filament_path_canvas detail panel.
//
// The widget paints its content into two lv_canvas children from a deferred
// refresh (layered_refresh), which early-returns while the widget still has a
// zero layout size. The widget must re-schedule that refresh once
// layout assigns a non-zero size (LV_EVENT_SIZE_CHANGED handler); otherwise the
// canvas stays permanently blank when the async outruns the first layout pass.
//
// These tests assert: (1) MIXED and PARALLEL topologies paint non-zero opaque
// overlay pixels once laid out, and (2) the canvas repaints when layout lands
// AFTER the create-time refresh already bailed pre-layout, the SIZE_CHANGED
// handler must re-schedule the refresh. (2) fails if that re-schedule is removed.

namespace {

// Find the overlay canvas child of the path-canvas widget. MIXED draws all of
// its lanes/dots/hub/nozzles into the overlay canvas.
lv_obj_t* overlay_canvas_of(lv_obj_t* widget) {
    lv_obj_t* last = nullptr;
    uint32_t n = lv_obj_get_child_count(widget);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* c = lv_obj_get_child(widget, i);
        if (lv_obj_check_type(c, &lv_canvas_class))
            last = c;
    }
    return last;
}

// Count pixels with non-zero alpha in the canvas image buffer. The overlay is
// ARGB8888 and cleared fully transparent each render, so any drawn geometry
// shows up as alpha > 0.
long count_opaque_pixels(lv_obj_t* canvas) {
    if (!canvas)
        return -1;
    int32_t w = lv_obj_get_width(canvas);
    int32_t h = lv_obj_get_height(canvas);
    long count = 0;
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            lv_color32_t px = lv_canvas_get_px(canvas, x, y);
            if (px.alpha != 0)
                ++count;
        }
    }
    return count;
}

// Configure the widget as a single-unit MIXED detail panel: 4 lanes, the last
// two hub-routed, with installed filament so lanes draw in filament color.
void configure_mixed(lv_obj_t* w) {
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::MIXED));
    // {direct, direct, hub-routed, hub-routed}
    ui_filament_path_canvas_set_slot_hub_routed(w, 0, false);
    ui_filament_path_canvas_set_slot_hub_routed(w, 1, false);
    ui_filament_path_canvas_set_slot_hub_routed(w, 2, true);
    ui_filament_path_canvas_set_slot_hub_routed(w, 3, true);
    // Installed filament on each lane (non-NONE segment so lanes are "filled").
    ui_filament_path_canvas_set_slot_filament(w, 0, static_cast<int>(helix::PathSegment::NOZZLE),
                                              0xE53935);
    ui_filament_path_canvas_set_slot_filament(w, 1, static_cast<int>(helix::PathSegment::SPOOL),
                                              0x1E88E5);
    ui_filament_path_canvas_set_slot_filament(w, 2, static_cast<int>(helix::PathSegment::NOZZLE),
                                              0x43A047);
    ui_filament_path_canvas_set_slot_filament(w, 3, static_cast<int>(helix::PathSegment::SPOOL),
                                              0xFDD835);
    ui_filament_path_canvas_set_slot_mapped_tool(w, 0, 0);
    ui_filament_path_canvas_set_slot_mapped_tool(w, 1, 1);
    ui_filament_path_canvas_set_slot_mapped_tool(w, 2, 2);
    ui_filament_path_canvas_set_slot_mapped_tool(w, 3, 2);
    ui_filament_path_canvas_set_active_slot(w, 0);
}

} // namespace

// The widget renders its canvas children from an lv_async_call that early-
// returns while the widget still has zero layout coords. In the live app a
// display refresh lays the widget out before that async fires; headless we must
// force the layout pass ourselves (then process_lvgl drives the async + render).
#define FORCE_RENDER()                                                                             \
    do {                                                                                           \
        lv_obj_update_layout(test_screen());                                                       \
        process_lvgl(120);                                                                         \
    } while (0)

// Pins the blank-canvas race fix. Reproduces the live ordering where the
// initial refresh (scheduled at create time) runs BEFORE layout assigns the
// widget a real size: layered_refresh() early-returns on its `w <= 0` guard and
// the pending refresh is consumed. The only thing that can repaint the
// canvas afterwards is the widget re-scheduling the refresh when layout finally
// gives it a non-zero size (LV_EVENT_SIZE_CHANGED handler). Without that
// handler the canvas stays blank forever, the freshly laid-out widget has no
// pending refresh, so pixels == 0 and this fails.
TEST_CASE_METHOD(LVGLTestFixture,
                 "canvas repaints when layout follows a pre-layout refresh (race fix)",
                 "[filament-path][canvas][mixed][race]") {
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    REQUIRE(w != nullptr);
    lv_obj_set_size(w, 400, 240);

    configure_mixed(w);

    // Drain the create-time async while the widget still has zero layout size
    // (width is 0 until lv_obj_update_layout runs). The refresh bails on its
    // w<=0 guard and is consumed, the canvas is blank at this point.
    process_lvgl(20);
    REQUIRE(lv_obj_get_width(w) == 0); // confirms the async outran layout

    // Now layout assigns the real size, firing LV_EVENT_SIZE_CHANGED. The widget
    // re-schedules the refresh here; the next pump must render. (Without the
    // re-schedule nothing repaints and the overlay stays empty.)
    lv_obj_update_layout(test_screen());
    process_lvgl(120);

    lv_obj_t* overlay = overlay_canvas_of(w);
    REQUIRE(overlay != nullptr);

    long pixels = count_opaque_pixels(overlay);
    INFO("post-layout opaque overlay pixels: " << pixels);
    REQUIRE(pixels > 200);
}
