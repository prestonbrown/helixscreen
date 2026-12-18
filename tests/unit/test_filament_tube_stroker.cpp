// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "board_identity.h"
#include "filament_tube_stroker.h"
#include "memory_utils.h"
#include "test_helpers/scoped_board.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {

const lv_color_t kBg = lv_color_hex(0x000000);
const lv_color_t kWall = lv_color_hex(0x2196F3);
const lv_color_t kBore = lv_color_hex(0xFF0000);
const lv_color_t IDLE = lv_color_hex(0x808080);

LaneStyle style(bool halo, int32_t gauge = 5) {
    return {kWall, kBore, kBg, gauge, halo};
}

bool same(lv_color_t a, lv_color_t b) {
    return lv_color_eq(a, b);
}

} // namespace

TEST_CASE("reduced effects follow the board row or low memory", "[filament-path][stroker]") {
    using helix::board::Board;
    using helix::board::info;
    using helix::ui::reduced_effects_for;
    CHECK(reduced_effects_for(info(Board::K2), false));
    CHECK(reduced_effects_for(info(Board::K1), true));
    CHECK_FALSE(reduced_effects_for(info(Board::K1), false));
    CHECK_FALSE(reduced_effects_for(info(Board::Generic), false));
}

TEST_CASE("Halo layer paints two opaque pre-blended bands", "[filament-path][stroker]") {
    TubePass out[4];
    REQUIRE(build_passes(style(true), TubeLayer::Halo, out, false) == 2);
    CHECK(out[0].width == 11);
    CHECK(out[1].width == 8);
    CHECK(out[0].opa == LV_OPA_COVER);
    CHECK(out[1].opa == LV_OPA_COVER);
    CHECK(same(out[0].color, tube_blend(kBg, kWall, 0.25f)));
    CHECK(same(out[1].color, tube_blend(kBg, kWall, 0.55f)));
}

TEST_CASE("Halo layer is empty when simple or not requested", "[filament-path][stroker]") {
    TubePass out[4];
    CHECK(build_passes(style(true), TubeLayer::Halo, out, true) == 0);
    CHECK(build_passes(style(false), TubeLayer::Halo, out, false) == 0);
}

TEST_CASE("Wall and bore layers are one opaque pass each", "[filament-path][stroker]") {
    TubePass out[4];
    REQUIRE(build_passes(style(true), TubeLayer::Wall, out, false) == 1);
    CHECK(same(out[0].color, kWall));
    CHECK(out[0].width == 5);
    CHECK(out[0].opa == LV_OPA_COVER);

    REQUIRE(build_passes(style(true), TubeLayer::Bore, out, false) == 1);
    CHECK(same(out[0].color, kBore));
    CHECK(out[0].width == 3);
    CHECK(out[0].opa == LV_OPA_COVER);

    // simple drops only the halo
    CHECK(build_passes(style(true), TubeLayer::Wall, out, true) == 1);
    CHECK(build_passes(style(true), TubeLayer::Bore, out, true) == 1);

    REQUIRE(build_passes(style(false, 3), TubeLayer::Bore, out, false) == 1);
    CHECK(out[0].width == 1);
}

TEST_CASE("lane_style maps load and route state to walls, bore and halo",
          "[filament-path][stroker]") {
    const lv_color_t fill = kBore;
    const lv_color_t accent = kWall;

    SECTION("empty idle lane: idle walls, background bore, no halo") {
        LaneStyle st = lane_style(false, false, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, IDLE));
        CHECK(same(st.bore, kBg));
        CHECK(same(st.bg, kBg));
        CHECK(st.width == 5);
        CHECK_FALSE(st.halo);
    }
    SECTION("loaded lane off the route: idle walls, filament bore") {
        LaneStyle st = lane_style(true, false, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, IDLE));
        CHECK(same(st.bore, fill));
        CHECK_FALSE(st.halo);
    }
    SECTION("loaded lane on the active route: accent walls, filament bore, halo") {
        LaneStyle st = lane_style(true, true, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, accent));
        CHECK(same(st.bore, fill));
        CHECK(st.halo);
    }
    SECTION("active but empty reads as idle") {
        LaneStyle st = lane_style(false, true, fill, IDLE, accent, kBg, 5);
        CHECK(same(st.wall, IDLE));
        CHECK(same(st.bore, kBg));
        CHECK_FALSE(st.halo);
    }
}

TEST_CASE("A lane paints halo, then wall, then bore", "[filament-path][stroker]") {
    TubePass out[4];
    REQUIRE(lane_passes(style(true), out, false) == 4);
    CHECK(out[0].width == 11);
    CHECK(out[1].width == 8);
    CHECK(same(out[2].color, kWall));
    CHECK(out[2].width == 5);
    CHECK(same(out[3].color, kBore));
    CHECK(out[3].width == 3);

    REQUIRE(lane_passes(style(true), out, true) == 2);
    CHECK(same(out[0].color, kWall));
    CHECK(same(out[1].color, kBore));
}

TEST_CASE_METHOD(LVGLTestFixture, "tube_accent lightens primary in light theme only",
                 "[filament-path][stroker]") {
    const bool original_dark = theme_manager_is_dark_mode();
    auto brightness = [](lv_color_t c) { return c.red + c.green + c.blue; };

    theme_manager_init(lv_display_get_default(), true);
    REQUIRE(theme_manager_is_dark_mode());
    CHECK(same(tube_accent(), theme_manager_get_color("primary")));

    theme_manager_init(lv_display_get_default(), false);
    REQUIRE_FALSE(theme_manager_is_dark_mode());
    const lv_color_t primary = theme_manager_get_color("primary");
    const lv_color_t accent = tube_accent();
    CHECK_FALSE(same(accent, primary));
    CHECK(brightness(accent) > brightness(primary));

    theme_manager_init(lv_display_get_default(), original_dark);
}

TEST_CASE("reduced_effects follows a board override instead of freezing the first board seen",
          "[filament-path][stroker]") {
    {
        helix::test::ScopedBoard board(helix::board::Board::K2);
        CHECK(helix::ui::reduced_effects());
    }
    helix::test::ScopedBoard board(helix::board::Board::Generic);
    CHECK(helix::ui::reduced_effects() == helix::get_system_memory_info().is_constrained_device());
}

namespace {
/// Whether anything at all is painted in rows [@p y1, @p y2] of columns [@p x1, @p x2].
bool painted_in(const lv_draw_buf_t* buf, int32_t x1, int32_t x2, int32_t y1, int32_t y2) {
    for (int32_t y = y1; y <= y2; ++y)
        for (int32_t x = x1; x <= x2; ++x)
            if (static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x, y))[3] > 0)
                return true;
    return false;
}
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "A tube's open end stops square at its end point; a closed end rounds past it",
                 "[filament-path][stroker]") {
    lv_draw_buf_t* buf = lv_draw_buf_create(60, 100, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(buf);
    lv_obj_t* canvas = lv_canvas_create(lv_screen_active());
    lv_canvas_set_draw_buf(canvas, buf);
    // A vertical tube 9 px wide from y = 30 to y = 70: a wall pass and a bore pass inside it.
    pg::FilamentPath path;
    path.add_line(30.0f, 30.0f, 30.0f, 70.0f);
    const TubePass passes[2] = {{lv_color_white(), 9, LV_OPA_COVER},
                                {lv_color_black(), 7, LV_OPA_COVER}};
    const auto paint = [&](bool open_start, bool open_end) {
        lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
        lv_layer_t layer;
        lv_canvas_init_layer(canvas, &layer);
        stroke_path(&layer, path, passes, 2, open_start, open_end);
        lv_canvas_finish_layer(canvas, &layer);
    };
    // Closed, the outline wraps past both ends.
    paint(false, false);
    CHECK(painted_in(buf, 26, 34, 26, 29));
    CHECK(painted_in(buf, 26, 34, 71, 74));
    // Open at its start only: nothing past the start, the end still rounded.
    paint(true, false);
    CHECK_FALSE(painted_in(buf, 20, 40, 0, 29));
    CHECK(painted_in(buf, 26, 34, 71, 74));
    // Open at both: nothing past either end, and the end row is the bore between two walls.
    paint(true, true);
    CHECK_FALSE(painted_in(buf, 20, 40, 70, 99));
    const auto* row = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, 0, 69));
    CHECK(row[30 * 4 + 0] < 64); // bore (black) at the middle, not wall (white)

    // The same holds where the last piece is an arc: a line along y = 40 into a quarter turn
    // about (30, 60) that ends at (50, 60), heading down.
    pg::FilamentPath bend;
    bend.add_line(10.0f, 40.0f, 30.0f, 40.0f);
    bend.add_arc(30.0f, 60.0f, 20.0f, -1.5707963f, 1.5707963f);
    const auto paint_bend = [&](bool open_end) {
        lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
        lv_layer_t layer;
        lv_canvas_init_layer(canvas, &layer);
        stroke_path(&layer, bend, passes, 2, false, open_end);
        lv_canvas_finish_layer(canvas, &layer);
    };
    paint_bend(false);
    CHECK(painted_in(buf, 46, 54, 61, 64));
    paint_bend(true);
    CHECK_FALSE(painted_in(buf, 40, 59, 61, 99));
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}
