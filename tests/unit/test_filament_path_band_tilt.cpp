// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "lvgl/lvgl.h"
#include "path_view_scale.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"

#include <cmath>
#include <functional>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::fpath;

namespace {

constexpr double kPi = 3.14159265358979323846;

/// The angle, in degrees below level to the right, of the long axis of what @p paint draws:
/// the principal axis of its pixels weighted by their coverage.
double drawn_angle_deg(lv_obj_t* canvas, const lv_draw_buf_t* buf,
                       const std::function<void(lv_layer_t*)>& paint) {
    lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    paint(&layer);
    lv_canvas_finish_layer(canvas, &layer);
    double sw = 0, sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0;
    for (uint32_t y = 0; y < buf->header.h; ++y) {
        for (uint32_t x = 0; x < buf->header.w; ++x) {
            const double a = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x, y))[3];
            sw += a;
            sx += a * x;
            sy += a * y;
            sxx += a * x * x;
            syy += a * y * y;
            sxy += a * x * y;
        }
    }
    if (sw <= 0)
        return NAN;
    const double mx = sx / sw, my = sy / sw;
    const double cxx = sxx / sw - mx * mx, cyy = syy / sw - my * my, cxy = sxy / sw - mx * my;
    return 0.5 * std::atan2(2 * cxy, cxx - cyy) * 180.0 / kPi;
}

/// A HUB canvas of four 100 px lanes under a unit whose bottom edge steps down @p step px a lane
/// to the right to the last lane's start at @p entry, its hub on the lanes' bus and a sensor at
/// the hub's outlet.
lv_obj_t* sloped_hub_canvas(lv_obj_t* screen, int32_t step = 20, int32_t entry = 60) {
    lv_obj_t* w = ui_filament_path_canvas_create(screen);
    lv_obj_set_size(w, 400, 400);
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_slot_width(w, 100);
    ui_filament_path_canvas_set_slot_overlap(w, 0);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(400, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_hub_sensor(w, true, true);
    ui_filament_path_canvas_set_hub_callback(w, [](lv_point_t, void*) {}, nullptr);
    lv_obj_t* grid = lv_obj_create(screen);
    lv_obj_set_size(grid, 400, 40);
    lv_obj_set_style_pad_all(grid, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW);
    for (int i = 0; i < 4; ++i)
        lv_obj_set_size(lv_obj_create(grid), 100, 40);
    ui_filament_path_canvas_set_slot_grid(w, grid);
    ui_filament_path_canvas_set_lane_entry(w, entry);
    for (int i = 0; i < 4; ++i) {
        ui_filament_path_canvas_set_lane_entry_rise(w, i, step * (3 - i));
        ui_filament_path_canvas_set_lane_band_drop(w, i, 12);
    }
    return w;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a lane's exit mark is drawn at its slope wherever it stands",
                 "[filament-path][bus]") {
    lv_draw_buf_t* buf = lv_draw_buf_create(80, 50, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(buf);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    // Each mark across a lane leaving a unit edge at that slope, at every quarter pixel.
    double worst = 0.0, worst_want = 0.0, worst_got = 0.0;
    int worst_gauge = 0;
    float worst_k = 0.0f, worst_fx = 0.0f, worst_fy = 0.0f;
    for (const float k : {0.1f, 0.18f, 0.25f, -0.18f}) {
        const float norm = std::sqrt(1.0f + k * k);
        const double want = std::atan(k) * 180.0 / kPi;
        for (const int gauge : {4, 6, 8}) {
            for (const float fx : {0.0f, 0.25f, 0.5f, 0.75f}) {
                for (const float fy : {0.0f, 0.25f, 0.5f, 0.75f}) {
                    SensorBand band{};
                    band.at = {40.0f + fx, 25.0f + fy};
                    band.tangent = {-k / norm, 1.0f / norm};
                    band.state = BandState::Loaded;
                    const double got = drawn_angle_deg(canvas, buf, [&](lv_layer_t* l) {
                        draw_sensor_band(l, band, gauge, lv_color_white());
                    });
                    const double err = std::isnan(got) ? 90.0 : std::fabs(got - want);
                    if (err > worst) {
                        worst = err;
                        worst_want = want;
                        worst_got = got;
                        worst_gauge = gauge;
                        worst_k = k;
                        worst_fx = fx;
                        worst_fy = fy;
                    }
                }
            }
        }
    }
    CAPTURE(worst_k, worst_gauge, worst_fx, worst_fy, worst_want, worst_got);
    CHECK(worst <= 1.0);

    // A level or plumb line keeps its ends.
    pg::PathPoint a{34.5f, 25.0f}, b{45.5f, 25.0f};
    snap_skewed_line(a, b);
    CHECK((a.x == 34.5f && b.x == 45.5f && a.y == 25.0f && b.y == 25.0f));
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a sloped hub's sensor mark lies along its bottom edge",
                 "[filament-path][bus]") {
    // A hub on the bus of a unit whose edge steps down to the right, its sensor at its outlet.
    lv_obj_t* w = sloped_hub_canvas(test_screen());
    lv_obj_update_layout(test_screen());
    process_lvgl(120);
    const FilamentPathData* d = get_data(w);
    const BaseGeometry g = compute_base_geometry(w, d);
    const LinearHubFrame f = compute_linear_hub_frame(*d, g);
    REQUIRE((f.hub_face && f.hub_face->slope > 0.05f));
    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);
    const SensorBand* hub = nullptr;
    for (int i = 0; i < plan.band_count; ++i)
        if (plan.bands[i].thickness == kHubSensorThickness)
            hub = &plan.bands[i];
    REQUIRE(hub);

    // At the outlet, the face's center column, a band's half thickness inside its bottom edge.
    const lv_area_t box = hub_box_drawn_area(*d, g, f);
    CHECK(hub->at.x == Catch::Approx((float)(box.x1 + box.x2) / 2.0f).margin(0.01));
    CHECK(hub->at.y ==
          Catch::Approx((float)(f.hub_y + f.hub_h / 2) - (kHubSensorThickness - 1) / 2.0f)
              .margin(0.01));

    // Drawn alone at the same place within a pixel, it lies at the face's slope.
    lv_draw_buf_t* buf = lv_draw_buf_create(80, 50, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(buf);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    SensorBand alone = *hub;
    alone.at = {40.0f + (hub->at.x - std::floor(hub->at.x)),
                25.0f + (hub->at.y - std::floor(hub->at.y))};
    const double got = drawn_angle_deg(canvas, buf, [&](lv_layer_t* l) {
        draw_sensor_band(l, alone, d->theme.tube_gauge, lv_color_white());
    });
    const double want = std::atan(f.hub_face->slope) * 180.0 / kPi;
    CAPTURE(want, got, d->theme.tube_gauge);
    CHECK(std::fabs(got - want) <= 1.0);
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a lane leaving a slanted unit edge is cut along it",
                 "[filament-path][bus]") {
    // Steep enough that a level end would leave a wall a pixel and more off the edge.
    lv_obj_t* w = sloped_hub_canvas(test_screen(), 50, 200);
    lv_obj_update_layout(test_screen());
    process_lvgl(120);
    const FilamentPathData* d = get_data(w);
    const BaseGeometry g = compute_base_geometry(w, d);
    const LinearHubFrame f = compute_linear_hub_frame(*d, g);
    const float k = lane_starts_slope(*d, g, f);
    REQUIRE(k > 0.4f);
    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);
    plan.band_count = 0; // the exit marks stand over the cut; this reads the tubes alone

    lv_draw_buf_t* buf = lv_draw_buf_create(400, 400, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(buf);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    paint_tubes(&layer, plan, tube_palette(*d));
    lv_canvas_finish_layer(canvas, &layer);

    // Down each lane's start, every painted column's top row stands on the edge there, within a
    // pixel, and nothing stands above it.
    const auto painted = [&](int32_t x, int32_t y) {
        return static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x, y))[3] > 0;
    };
    int columns = 0;
    float worst = 0.0f;
    int worst_lane = -1;
    int32_t worst_x = 0;
    for (int i = 0; i < 4; ++i) {
        const float x = (float)g.slot_x[i];
        const float start = (float)lane_start_y(*d, f, i);
        for (int32_t c = (int32_t)x - 10; c <= (int32_t)x + 10; ++c) {
            const float edge = start + k * ((float)c + 0.5f - x);
            const int32_t from = std::max<int32_t>(0, (int32_t)edge - 12);
            int32_t top = -1;
            for (int32_t y = from; y <= (int32_t)edge + 3 && top < 0; ++y)
                if (painted(c, y))
                    top = y;
            if (top < 0)
                continue;
            ++columns;
            const float off = std::fabs((float)top - edge);
            if (off > worst) {
                worst = off;
                worst_lane = i;
                worst_x = c;
            }
        }
    }
    CAPTURE(k, worst_lane, worst_x, worst, columns, d->theme.tube_gauge);
    CHECK(columns >= 4 * d->theme.tube_gauge);
    CHECK(worst <= 1.0f);
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}
