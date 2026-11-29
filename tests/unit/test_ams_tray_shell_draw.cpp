// SPDX-License-Identifier: GPL-3.0-or-later
//
// The live tray's lid and box primitives: build_lid's caps and hull, and fill_box.

#include "../lvgl_test_fixture.h"
#include "ams_tray_shell_draw.h"
#include "ams_unit_shell.h"

#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::tray;
using Catch::Approx;

namespace {

TrayBox lid_box() {
    const float dz = box_depth(110);
    return {20, 420, 100, 140, dz, box_rise(dz), 10};
}

float turn(PointF o, PointF a, PointF b) {
    return (a.x - o.x) * (b.y - o.y) - (a.y - o.y) * (b.x - o.x);
}

/// Every cap sample of @p lid lies inside its hull.
void check_hull_holds_caps(const Lid& lid) {
    REQUIRE(lid.hull_n >= 3);
    float area = 0;
    for (int i = 0; i < lid.hull_n; ++i) {
        const PointF a = lid.hull[i], b = lid.hull[(i + 1) % lid.hull_n];
        area += a.x * b.y - b.x * a.y;
    }
    const float side = area < 0 ? -1.0f : 1.0f;
    bool inside = true;
    for (const PointF* cap : {lid.left, lid.right}) {
        for (int p = 0; p < kCapPoints; ++p) {
            for (int i = 0; i < lid.hull_n; ++i) {
                const PointF a = lid.hull[i], b = lid.hull[(i + 1) % lid.hull_n];
                inside = inside && side * turn(a, b, cap[p]) >= -1e-3f;
            }
        }
    }
    CHECK(inside);
}

} // namespace

TEST_CASE("tray shell draw: a shell's lid takes both caps and its flat top from the profile",
          "[ams][tray][unit-art]") {
    const UnitShell* shell = unit_shell_by_id("ace_pro");
    REQUIRE(shell != nullptr);
    const TrayBox box = lid_box();
    const ShellView view{box, shell, 110.0f, nullptr, 0};
    Lid lid;
    build_lid(view, box, 0.0f, 60, 380, lid);

    PointF left[kCapPoints], right[kCapPoints];
    shell_cap_polyline(box, *shell, 110.0f, 60, left, kCapPoints);
    shell_cap_polyline(box, *shell, 110.0f, 380, right, kCapPoints);
    int first = -1, last = -1;
    REQUIRE(shell_lid_top_run(*shell, kCapPoints, first, last));
    bool caps_match = true;
    for (int i = 0; i < kCapPoints; ++i) {
        caps_match = caps_match && lid.left[i].x == Approx(left[i].x) &&
                     lid.left[i].y == Approx(left[i].y) && lid.right[i].x == Approx(right[i].x) &&
                     lid.right[i].y == Approx(right[i].y);
    }
    CHECK(caps_match);
    CHECK(lid.top_first == first);
    CHECK(lid.top_last == last);
    CHECK(lid.box.fl == 60);
    CHECK(lid.box.fr == 380);
    check_hull_holds_caps(lid);
}

TEST_CASE("tray shell draw: a generic lid draws a dome cap each end and no flat top",
          "[ams][tray][unit-art]") {
    const TrayBox box = lid_box();
    const ShellView view{box, nullptr, 110.0f, nullptr, 0};
    Lid lid;
    build_lid(view, box, 30.0f, 60, 380, lid);

    PointF left[kCapPoints], right[kCapPoints];
    cap_polyline(box, 30.0f, 60, left, kCapPoints);
    cap_polyline(box, 30.0f, 380, right, kCapPoints);
    bool caps_match = true;
    for (int i = 0; i < kCapPoints; ++i) {
        caps_match = caps_match && lid.left[i].x == Approx(left[i].x) &&
                     lid.left[i].y == Approx(left[i].y) && lid.right[i].x == Approx(right[i].x) &&
                     lid.right[i].y == Approx(right[i].y);
    }
    CHECK(caps_match);
    CHECK(lid.top_first == -1);
    CHECK(lid.top_last == -1);
    check_hull_holds_caps(lid);
}

TEST_CASE_METHOD(LVGLTestFixture, "tray shell draw: fill_box paints its rectangle and nothing else",
                 "[ams][tray][unit-art]") {
    lv_draw_buf_t* buf = lv_draw_buf_create(80, 60, LV_COLOR_FORMAT_ARGB8888, 0);
    REQUIRE(buf != nullptr);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    fill_box(&layer, lv_point_t{5, 5}, 10, 10, 30, 25, 0xff0000);
    lv_canvas_finish_layer(canvas, &layer);

    const auto px = [&](int x, int y) {
        const uint8_t* p = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x, y));
        return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
    };
    CHECK(px(25, 25) == 0xffff0000u);
    CHECK((px(8, 8) >> 24) == 0u);
    CHECK((px(45, 25) >> 24) == 0u);
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "tray shell draw: a printed unit's front takes the user's colors by region",
                 "[ams][tray][unit-art][unit-colors]") {
    const UnitShell* shell = unit_shell_by_id("box_turtle");
    REQUIRE(shell != nullptr);
    REQUIRE(shell->body_region >= 0);
    const TrayBox box = lid_box();
    const float lane_x[1] = {150.0f};
    helix::UnitColors colors;
    colors.main = 0xC02080;
    colors.accent = 0x2040C0;
    colors.panels = 0x20C0C0;

    lv_draw_buf_t* buf = lv_draw_buf_create(480, 200, LV_COLOR_FORMAT_ARGB8888, 0);
    REQUIRE(buf != nullptr);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    const auto px = [&](float x, float y) {
        const uint8_t* p = static_cast<const uint8_t*>(
            lv_draw_buf_goto_xy(buf, (uint32_t)std::lround(x), (uint32_t)std::lround(y)));
        return (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
    };
    // The right side halfway back, clear of the corner block at its back end, and that block.
    const PointF top_front = cheek_point(box, *shell, 110.0f, box.fr, 0);
    const PointF top_back = cheek_point(box, *shell, 110.0f, box.fr, shell->cheek_n - 1);
    const PointF side = {(top_front.x + top_back.x) / 2,
                         ((top_front.y + top_back.y) / 2 + box.fb - box.rise / 2) / 2};
    const float back_x = box.fr + kDepthSkew * box.depth;
    const PointF corner = {back_x - 4.0f, (box.ft + box.fb) / 2 - box.rise};
    REQUIRE(side.x < back_x - 8.0f);
    REQUIRE(back_x < 480.0f);
    // Each part's middle, then the side and the corner, drawn with and without the user's colors.
    const auto draw_parts = [&](const ShellView& view, std::vector<uint32_t>& out) {
        lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
        lv_layer_t layer;
        lv_canvas_init_layer(canvas, &layer);
        draw_shell_front(view, &layer, lv_point_t{0, 0});
        lv_canvas_finish_layer(canvas, &layer);
        out.clear();
        for (int p = 0; p < shell->front_n; ++p) {
            float b[4];
            front_part_box(box, shell->front[p], 110.0f, lane_x[0], b);
            out.push_back(px((b[0] + b[2]) / 2, (b[1] + b[3]) / 2));
        }
        out.push_back(px(side.x, side.y));
        out.push_back(px(corner.x, corner.y));
    };
    std::vector<uint32_t> baked, picked;
    draw_parts(ShellView{box, shell, 110.0f, lane_x, 1}, baked);
    draw_parts(ShellView{box, shell, 110.0f, lane_x, 1, colors}, picked);

    int recolored = 0;
    for (int p = 0; p < shell->front_n; ++p) {
        const FrontPart& part = shell->front[p];
        INFO("part " << p);
        CHECK(baked[p] == part.color);
        CHECK(picked[p] ==
              helix::unit_color_part(part.color, part.region, shell->color_defaults, colors));
        recolored += part.region >= 0 && picked[p] != part.color ? 1 : 0;
    }
    // Every region tagged on the front shows in its pick; the untagged tick keeps its white.
    CHECK(recolored == 5);
    const size_t side_at = static_cast<size_t>(shell->front_n);
    CHECK(baked[side_at] == shell->body);
    CHECK(picked[side_at] ==
          helix::unit_color_part(shell->body, shell->body_region, shell->color_defaults, colors));
    CHECK(baked[side_at + 1] == shell->corner);
    CHECK(picked[side_at + 1] == helix::unit_color_part(shell->corner, shell->corner_region,
                                                        shell->color_defaults, colors));
    CHECK(picked[side_at] != shell->body);
    CHECK(picked[side_at + 1] != shell->corner);
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}
