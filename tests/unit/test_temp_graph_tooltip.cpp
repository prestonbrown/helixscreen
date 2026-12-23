// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/temp_graph_internal.h"
#include "../../include/temp_graph_tooltip.h"
#include "../../include/theme_manager.h"
#include "../../include/ui_temp_graph.h"
#include "../lvgl_test_fixture.h"
#include "../ui_test_utils.h"
#include "lvgl/lvgl.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

using helix::temp_graph::detail::find_meta_by_id;
using helix::temp_graph::detail::kTempGraphTooltipHitRadiusPx;
using helix::temp_graph::detail::temp_graph_compute_geometry;
using helix::temp_graph::detail::temp_graph_geometry_t;
using helix::temp_graph::detail::temp_graph_tooltip_box_area;
using helix::temp_graph::detail::tooltip_hit_test;

// Mirrors TempGraphTestFixture in test_temp_graph.cpp (headless display + a
// parent screen). Kept local rather than shared because that fixture is defined
// inline in its own TU.
class TooltipTestFixture : public LVGLTestFixture {
  public:
    TooltipTestFixture() {
        screen = lv_obj_create(NULL);
    }
    /// A destroyed graph's chart waits on an async delete; deleting the screen
    /// cancels it, so it cannot fire inside a later case.
    ~TooltipTestFixture() override {
        lv_obj_delete(screen);
    }
    lv_obj_t* screen;

    /// Graph with a settled layout, a 0-300 deci range, and a known plot rect.
    ui_temp_graph_t* make_graph() {
        ui_temp_graph_t* g = ui_temp_graph_create(screen);
        REQUIRE(g != nullptr);
        lv_obj_set_size(g->chart, 600, 300);
        ui_temp_graph_set_temp_range(g, 0.0f, 300.0f);
        lv_obj_update_layout(screen);
        return g;
    }

    /// Absolute pixel position of logical sample `idx` for `series_id`, using the
    /// same mapping the chart draws with.
    lv_point_t point_pos(ui_temp_graph_t* g, SeriesId series_id, int idx) {
        temp_graph_geometry_t geo{};
        REQUIRE(temp_graph_compute_geometry(g, &geo));
        const int32_t pc = static_cast<int32_t>(geo.point_count);
        const ui_temp_series_meta_t* meta = find_meta_by_id(g, series_id);
        REQUIRE(meta != nullptr);
        int32_t* y = lv_chart_get_series_y_array(g->chart, meta->chart_series);
        uint32_t sp = lv_chart_get_x_start_point(g->chart, meta->chart_series);
        int32_t v = y[(sp + idx) % pc];
        lv_point_t p;
        p.x = geo.cx1 + idx * (geo.cw - 1) / (pc - 1);
        p.y = (geo.cy1 + geo.ch) - lv_map(v, geo.y_min, geo.y_max, 0, geo.ch);
        return p;
    }
};

TEST_CASE_METHOD(TooltipTestFixture, "hit test finds the sample under the tap, within the radius",
                 "[ui][tooltip]") {
    ui_temp_graph_t* g = make_graph();
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    for (int i = 0; i < 20; i++) {
        ui_temp_graph_update_series_with_time(g, id, 100.0f + i, 1000000000000LL + i * 3000);
    }
    const int last = g->point_count - 1;
    lv_point_t p = point_pos(g, id, last);

    auto hit = tooltip_hit_test(g, p.x, p.y);
    REQUIRE(hit.has_value());
    CHECK(hit->series_id == id);
    CHECK(hit->logical_index == last);
    CHECK(hit->deci_temp == 1190); // 119.0 deg, the 20th sample
    CHECK(hit->timestamp_ms == g->latest_point_time_ms);

    ui_temp_graph_destroy(g);

    // Just inside, then clearly outside, straight down from the point. A flat line, so no
    // earlier segment runs below it.
    ui_temp_graph_t* flat = make_graph();
    SeriesId flat_id = ui_temp_graph_add_series(flat, "Nozzle", lv_color_hex(0xFF4444));
    for (int i = 0; i < 20; i++) {
        ui_temp_graph_update_series_with_time(flat, flat_id, 100.0f, 1000000000000LL + i * 3000);
    }
    p = point_pos(flat, flat_id, flat->point_count - 1);
    REQUIRE(tooltip_hit_test(flat, p.x, p.y + kTempGraphTooltipHitRadiusPx - 2).has_value());
    REQUIRE_FALSE(tooltip_hit_test(flat, p.x, p.y + kTempGraphTooltipHitRadiusPx + 5).has_value());

    ui_temp_graph_destroy(flat);
}

// Distance is measured to the drawn LINE, not only to the sample points. On a
// steep run (a heater ramp) consecutive samples are far apart vertically, so a
// tap landing squarely on the visible line can be outside the radius of BOTH
// endpoints. The two REQUIRE(far(...)) lines below are what give this test its
// teeth: they assert the tap is in exactly the region point-only hit testing
// cannot serve, so reverting to sample-only distance turns the final
// REQUIRE(hit.has_value()) red.
TEST_CASE_METHOD(TooltipTestFixture, "tap on a steep segment between samples still hits",
                 "[ui][tooltip]") {
    ui_temp_graph_t* g = make_graph();
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    // Alternating extremes make each drawn segment nearly vertical: adjacent
    // samples sit ~1.5px apart in x (600px / 399 gaps) but ~280px apart in y.
    for (int i = 0; i < 10; i++) {
        ui_temp_graph_update_series_with_time(g, id, (i % 2) ? 290.0f : 10.0f,
                                              1000000000000LL + i * 3000);
    }
    const int last = g->point_count - 1;
    const lv_point_t a = point_pos(g, id, last - 1);
    const lv_point_t b = point_pos(g, id, last);

    const int32_t mx = (a.x + b.x) / 2;
    const int32_t my = (a.y + b.y) / 2;

    constexpr int64_t r2 =
        static_cast<int64_t>(kTempGraphTooltipHitRadiusPx) * kTempGraphTooltipHitRadiusPx;
    auto far_from = [&](lv_point_t p) {
        const int64_t dx = p.x - mx;
        const int64_t dy = p.y - my;
        return dx * dx + dy * dy > r2;
    };
    REQUIRE(far_from(a));
    REQUIRE(far_from(b));

    auto hit = tooltip_hit_test(g, mx, my);
    REQUIRE(hit.has_value());
    CHECK(hit->series_id == id);
    // Attributed to a real sample, never an interpolated point.
    CHECK((hit->logical_index == last || hit->logical_index == last - 1));

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TooltipTestFixture, "hit test picks the nearest of two series", "[ui][tooltip]") {
    ui_temp_graph_t* g = make_graph();
    SeriesId hot = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    SeriesId cold = ui_temp_graph_add_series(g, "Bed", lv_color_hex(0x44FF44));
    for (int i = 0; i < 20; i++) {
        int64_t ts = 1000000000000LL + i * 3000;
        ui_temp_graph_update_series_with_time(g, hot, 200.0f, ts);
        ui_temp_graph_update_series_with_time(g, cold, 60.0f, ts);
    }
    const int last = g->point_count - 1;
    lv_point_t hot_p = point_pos(g, hot, last);

    // 3px below the hot line: far from the cold line, which sits much lower.
    auto hit = tooltip_hit_test(g, hot_p.x, hot_p.y + 3);
    REQUIRE(hit.has_value());
    CHECK(hit->series_id == hot);

    ui_temp_graph_destroy(g);
}

TEST_CASE_METHOD(TooltipTestFixture, "hidden series are never candidates", "[ui][tooltip]") {
    ui_temp_graph_t* g = make_graph();
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    for (int i = 0; i < 20; i++) {
        ui_temp_graph_update_series_with_time(g, id, 150.0f, 1000000000000LL + i * 3000);
    }
    lv_point_t p = point_pos(g, id, g->point_count - 1);
    REQUIRE(tooltip_hit_test(g, p.x, p.y).has_value());

    ui_temp_graph_show_series(g, id, false);
    REQUIRE_FALSE(tooltip_hit_test(g, p.x, p.y).has_value());

    ui_temp_graph_destroy(g);
}

// Array mode (set_series_data) clears to POINT_NONE and writes exactly `count`
// points. A gap is neither a candidate nor one end of a drawn segment.
TEST_CASE_METHOD(TooltipTestFixture, "POINT_NONE slots are never hit", "[ui][tooltip]") {
    ui_temp_graph_t* g = make_graph();
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    float temps[3] = {10.0f, 290.0f, 10.0f};
    ui_temp_graph_set_series_data(g, id, temps, 3);

    temp_graph_geometry_t geo{};
    REQUIRE(temp_graph_compute_geometry(g, &geo));
    const lv_point_t first = point_pos(g, id, g->point_count - 3);

    // Halfway between the oldest real sample and the plot's left edge at the
    // same height: over the gap, well away from any drawn line.
    const int32_t mx = (geo.cx1 + first.x) / 2;
    REQUIRE(first.x - mx > kTempGraphTooltipHitRadiusPx);
    CHECK_FALSE(tooltip_hit_test(g, mx, first.y).has_value());

    // POINT_NONE is INT32_MAX, which lv_map clamps to the top of the plot: a
    // gap taken for a sample would be hit in the top-left corner.
    CHECK_FALSE(tooltip_hit_test(g, geo.cx1 + 2, geo.cy1).has_value());

    ui_temp_graph_destroy(g);
}

using helix::temp_graph::detail::target_deci_at;

TEST_CASE_METHOD(TooltipTestFixture, "each sample reports the target it was taken under",
                 "[ui][tooltip][target]") {
    ui_temp_graph_t* g = make_graph();
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    SeriesId off = ui_temp_graph_add_series(g, "MCU", lv_color_hex(0x4444FF));

    // 5 samples, each with a DIFFERENT target, so an off-by-N is visible.
    for (int i = 0; i < 5; i++) {
        const int64_t ts = 1000000000000LL + i * 3000;
        ui_temp_graph_set_current_target(g, id, 200.0f + i, true);
        ui_temp_graph_update_series_with_time(g, id, 150.0f + i, ts);
        ui_temp_graph_update_series_with_time(g, off, 40.0f, ts);
    }

    const ui_temp_series_meta_t* meta = find_meta_by_id(g, id);
    REQUIRE(meta->target_head == 5);
    const int pc = g->point_count;
    CHECK(target_deci_at(meta, pc, pc - 1) == 2040); // newest
    CHECK(target_deci_at(meta, pc, pc - 5) == 2000); // oldest real sample
    CHECK(target_deci_at(meta, pc, pc - 6) == 0);    // before any data
    CHECK(target_deci_at(meta, pc, 0) == 0);

    struct Row {
        SeriesId series;
        int deci_target;
    };
    for (const Row& row : {Row{id, 2040}, Row{off, 0}}) {
        CAPTURE(row.deci_target);
        lv_point_t p = point_pos(g, row.series, pc - 1);
        auto hit = tooltip_hit_test(g, p.x, p.y);
        REQUIRE(hit.has_value());
        CHECK(hit->deci_target == row.deci_target);
    }

    ui_temp_graph_destroy(g);
}

using helix::temp_graph::detail::temp_graph_tooltip_on_sample_pushed;
using helix::temp_graph::detail::temp_graph_tooltip_pin;
using helix::temp_graph::detail::temp_graph_tooltip_pinned;

TEST_CASE_METHOD(TooltipTestFixture, "pin rides left and dismisses off the edge",
                 "[ui][tooltip][lifecycle]") {
    ui_temp_graph_t* g = make_graph();
    ui_temp_graph_set_tooltip_enabled(g, true);
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    for (int i = 0; i < 5; i++) {
        ui_temp_graph_update_series_with_time(g, id, 150.0f, 1000000000000LL + i * 3000);
    }
    lv_point_t p = point_pos(g, id, g->point_count - 1);
    auto hit = tooltip_hit_test(g, p.x, p.y);
    REQUIRE(hit.has_value());
    temp_graph_tooltip_pin(g, *hit);

    const int pinned_at = temp_graph_tooltip_pinned(g)->logical_index;
    REQUIRE(pinned_at == g->point_count - 1);

    // Each push to THIS series walks the pin one slot left.
    ui_temp_graph_update_series_with_time(g, id, 151.0f, 1000000000000LL + 5 * 3000);
    REQUIRE(temp_graph_tooltip_pinned(g) != nullptr);
    CHECK(temp_graph_tooltip_pinned(g)->logical_index == pinned_at - 1);
    // Text never changes: it still describes the original sample.
    CHECK(temp_graph_tooltip_pinned(g)->deci_temp == 1500);

    // Walk it off the left edge.
    for (int i = 0; i < g->point_count + 2; i++) {
        ui_temp_graph_update_series_with_time(g, id, 152.0f, 1000000000000LL + (6 + i) * 3000);
    }
    CHECK(temp_graph_tooltip_pinned(g) == nullptr);

    ui_temp_graph_destroy(g);
}

// temp_graph_tooltip_draw_cb is registered once at graph creation, so a disable
// must leave it in place and enabling again must not add a second.
TEST_CASE_METHOD(TooltipTestFixture, "a pin stays with its series and is dismissed with it",
                 "[ui][tooltip][lifecycle]") {
    ui_temp_graph_t* g = make_graph();
    ui_temp_graph_set_tooltip_enabled(g, true);
    SeriesId a = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    SeriesId b = ui_temp_graph_add_series(g, "Bed", lv_color_hex(0x44FF44));
    for (int i = 0; i < 5; i++) {
        int64_t ts = 1000000000000LL + i * 3000;
        ui_temp_graph_update_series_with_time(g, a, 200.0f, ts);
        ui_temp_graph_update_series_with_time(g, b, 60.0f, ts);
    }
    lv_point_t p = point_pos(g, a, g->point_count - 1);
    auto pin = [&] {
        auto hit = tooltip_hit_test(g, p.x, p.y);
        REQUIRE(hit.has_value());
        REQUIRE(hit->series_id == a);
        temp_graph_tooltip_pin(g, *hit);
        REQUIRE(temp_graph_tooltip_pinned(g) != nullptr);
    };

    pin();
    const int before = temp_graph_tooltip_pinned(g)->logical_index;
    ui_temp_graph_update_series_with_time(g, b, 61.0f, 1000000000000LL + 5 * 3000);
    CHECK(temp_graph_tooltip_pinned(g)->logical_index == before);

    ui_temp_graph_show_series(g, b, false); // unrelated series
    CHECK(temp_graph_tooltip_pinned(g) != nullptr);
    ui_temp_graph_show_series(g, a, false); // the pinned one
    CHECK(temp_graph_tooltip_pinned(g) == nullptr);
    ui_temp_graph_show_series(g, a, true);

    pin();
    ui_temp_graph_set_tooltip_enabled(g, false);
    CHECK(temp_graph_tooltip_pinned(g) == nullptr);
    CHECK_FALSE(ui_temp_graph_tooltip_is_enabled(g));

    ui_temp_graph_set_tooltip_enabled(g, true);
    pin();
    int draw_cb_count = 0;
    const uint32_t count = lv_obj_get_event_count(g->chart);
    for (uint32_t i = 0; i < count; i++) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(g->chart, i);
        if (lv_event_dsc_get_cb(dsc) == helix::temp_graph::detail::temp_graph_tooltip_draw_cb) {
            draw_cb_count++;
        }
    }
    CHECK(draw_cb_count == 1);

    ui_temp_graph_remove_series(g, a);
    CHECK(temp_graph_tooltip_pinned(g) == nullptr);

    ui_temp_graph_destroy(g);
}

// ui_temp_graph_destroy defers the chart's deletion (L081), so the chart outlives
// `g` by one async tick, and a click in that window reaches any callback still
// registered with `g` as user_data. Firing it would be a use-after-free that may
// not crash, so this checks that no descriptor on the chart still carries `g`.
TEST_CASE_METHOD(TooltipTestFixture, "destroy severs the press callback before chart deletion",
                 "[ui][tooltip][lifecycle][crash]") {
    ui_temp_graph_t* g = make_graph();
    ui_temp_graph_set_tooltip_enabled(g, true);
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    ui_temp_graph_update_series_with_time(g, id, 150.0f, 1000000000000LL);
    lv_point_t p = point_pos(g, id, g->point_count - 1);
    temp_graph_tooltip_pin(g, *tooltip_hit_test(g, p.x, p.y));
    REQUIRE(temp_graph_tooltip_pinned(g) != nullptr);

    lv_obj_t* chart = g->chart; // captured before destroy frees `g`
    ui_temp_graph_destroy(g);

    const uint32_t count = lv_obj_get_event_count(chart);
    for (uint32_t i = 0; i < count; i++) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(chart, i);
        CHECK(lv_event_dsc_get_user_data(dsc) != static_cast<void*>(g));
    }
}

// Plot at x 100..500, y 50..250. A long series name can measure wider than the
// plot on a 480x272 panel, so an oversized box must hold both edges at once.
TEST_CASE("caption box stays by its point and inside the plot", "[ui][tooltip][layout]") {
    helix::temp_graph::detail::temp_graph_geometry_t geo{};
    geo.cx1 = 100;
    geo.cy1 = 50;
    geo.cw = 400;
    geo.ch = 200;

    struct Row {
        const char* name;
        int px, py, w, h;
    };
    const Row rows[] = {
        {"room above", 300, 200, 120, 34},      {"near the top", 300, 60, 120, 34},
        {"near the right", 498, 200, 120, 34},  {"near the left", 102, 200, 120, 34},
        {"wider than plot", 300, 200, 450, 34}, {"taller than plot", 300, 200, 120, 250},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const lv_area_t a = temp_graph_tooltip_box_area(geo, row.px, row.py, row.w, row.h);
        CHECK(a.x1 >= geo.cx1);
        CHECK(a.x2 <= geo.cx1 + geo.cw);
        CHECK(a.y1 >= geo.cy1);
        CHECK(a.y2 <= geo.cy1 + geo.ch);
    }

    const lv_area_t above = temp_graph_tooltip_box_area(geo, 300, 200, 120, 34);
    CHECK(above.y2 < 200);
    CHECK((above.x1 + above.x2) / 2 == 300);
    CHECK(temp_graph_tooltip_box_area(geo, 300, 60, 120, 34).y1 > 60); // flips below
}

TEST_CASE_METHOD(TooltipTestFixture, "the time axis follows a wall-clock step",
                 "[ui][temp_graph][clock_step]") {
    // Samples pushed while the clock read 1970 (an ESP32 before SNTP), then one
    // after the clock is set: the window is the last point_count slots ending at
    // the newest push, not a span from 1970.
    ui_temp_graph_t* g = make_graph();
    SeriesId id = ui_temp_graph_add_series(g, "Nozzle", lv_color_hex(0xFF4444));
    for (int i = 0; i < 20; i++) {
        ui_temp_graph_update_series_with_time(g, id, 100.0f + i, 60000LL + i * 3000);
    }
    const int64_t now_ms = 1791178240000LL;
    ui_temp_graph_update_series_with_time(g, id, 120.0f, now_ms);

    const auto axis = helix::temp_graph::detail::temp_graph_time_axis(g);
    CHECK(axis.latest_ms == now_ms);
    CHECK(axis.total_ms ==
          static_cast<int64_t>(g->point_count) * UI_TEMP_GRAPH_SAMPLE_INTERVAL_SEC * 1000);
    CHECK(axis.leftmost_ms == now_ms - axis.total_ms);

    // A sample taken on the 1970 clock reads as one slot before the newest.
    const int prev = g->point_count - 2;
    lv_point_t p = point_pos(g, id, prev);
    auto hit = tooltip_hit_test(g, p.x, p.y);
    REQUIRE(hit.has_value());
    CHECK(hit->deci_temp == 1190);
    CHECK(hit->timestamp_ms == now_ms - UI_TEMP_GRAPH_SAMPLE_INTERVAL_SEC * 1000);

    ui_temp_graph_destroy(g);
}
