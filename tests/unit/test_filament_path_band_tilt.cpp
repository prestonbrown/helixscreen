// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "lvgl/lvgl.h"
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
