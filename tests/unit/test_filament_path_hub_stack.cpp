// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_path_hub_stack.cpp
 * @brief HUB topology with the bypass hidden: the hub and buffer stack down
 *        onto the toolhead, and the output run reaches the nozzle as one
 *        contiguous route.
 */

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "lvgl/lvgl.h"
#include "path_view_scale.h"
#include "settings_manager.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"

#include <algorithm>
#include <cmath>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::fpath;

namespace {

constexpr int32_t kCanvasW = 420;
constexpr int32_t kCanvasH = 420;

struct HubCanvas {
    lv_obj_t* obj = nullptr;
    FilamentPathData* data = nullptr;
};

class HubStackFixture : public LVGLTestFixture {
  public:
    HubCanvas make(bool buffer, bool bypass, int slots = 2) {
        HubCanvas c;
        c.obj = ui_filament_path_canvas_create(test_screen());
        REQUIRE(c.obj != nullptr);
        lv_obj_set_size(c.obj, kCanvasW, kCanvasH);
        ui_filament_path_canvas_set_topology(c.obj, 1);
        ui_filament_path_canvas_set_slot_count(c.obj, slots);
        ui_filament_path_canvas_set_slot_width(c.obj, 80);
        ui_filament_path_canvas_set_slot_overlap(c.obj, 0);
        ui_filament_path_canvas_set_show_bypass(c.obj, bypass);
        ui_filament_path_canvas_set_buffer_info(c.obj, buffer, 0);
        c.data = get_data(c.obj);
        REQUIRE(c.data != nullptr);
        return c;
    }

    void load(const HubCanvas& c, int segment, int error_segment = 0) {
        ui_filament_path_canvas_set_active_slot(c.obj, 0);
        ui_filament_path_canvas_set_filament_color(c.obj, 0x44AAFF);
        ui_filament_path_canvas_set_filament_segment(c.obj, segment);
        ui_filament_path_canvas_set_error_segment(c.obj, error_segment);
    }

    void render(const HubCanvas& c) {
        lv_obj_update_layout(test_screen());
        ui_filament_path_canvas_refresh(c.obj);
        process_lvgl(100);
    }
};

pg::PathPoint seg_start(const pg::PathSeg& s) {
    if (s.type == pg::PathSeg::LINE)
        return s.p0;
    return {s.center.x + s.radius * std::cos(s.start_angle),
            s.center.y + s.radius * std::sin(s.start_angle)};
}

pg::PathPoint seg_end(const pg::PathSeg& s) {
    if (s.type == pg::PathSeg::LINE)
        return s.p1;
    const float a = s.start_angle + s.sweep;
    return {s.center.x + s.radius * std::cos(a), s.center.y + s.radius * std::sin(a)};
}

// Whether one of @p path's segments ends within half a pixel of (@p x, @p y).
bool passes(const pg::FilamentPath& path, float x, float y) {
    for (int s = 0; s < path.count; ++s) {
        const pg::PathPoint p = seg_end(path.segs[s]);
        if (std::fabs(p.x - x) < 0.5f && std::fabs(p.y - y) < 0.5f)
            return true;
    }
    return false;
}

void check_contiguous(const pg::FilamentPath& route) {
    REQUIRE(route.count > 2);
    for (int i = 1; i < route.count; ++i) {
        CAPTURE(i);
        CHECK(seg_start(route.segs[i]).x ==
              Catch::Approx(seg_end(route.segs[i - 1]).x).margin(0.01));
        CHECK(seg_start(route.segs[i]).y ==
              Catch::Approx(seg_end(route.segs[i - 1]).y).margin(0.01));
    }
}

// The index of the route segment starting at y, or -1.
int segment_starting_at(const pg::FilamentPath& route, float y) {
    for (int i = 0; i < route.count; ++i)
        if (std::fabs(seg_start(route.segs[i]).y - y) < 0.5f)
            return i;
    return -1;
}

// Where a tube meets the toolhead: its filament inlet.
float inlet_y(const HubCanvas& c) {
    return (float)path_toolhead_inlet(c.data->path_cache.nozzle_y, c.data->path_cache.tool_scale).y;
}

// The plan the canvas painted, rebuilt from its own state.
const PathPlan& plan_of(const HubCanvas& c, LinearHubFrame* frame_out) {
    static PathPlan plan;
    const BaseGeometry g = compute_base_geometry(c.obj, c.data);
    *frame_out = compute_linear_hub_frame(
        *c.data, g, toolhead_top_y(linear_hub_nozzle_y(*c.data, g), canvas_head_scale(*c.data, g)));
    plan_linear_hub(*frame_out, *c.data, g, plan);
    return plan;
}

int32_t ratio_y(const HubCanvas& c, float ratio) {
    lv_area_t a;
    lv_obj_get_coords(c.obj, &a);
    return a.y1 + static_cast<int32_t>(lv_area_get_height(&a) * ratio);
}

int32_t center_y(const lv_area_t& a) {
    return (a.y1 + a.y2) / 2;
}

// The buffer stands on the trunk's final vertical drop: every piece of the active route across
// its control's height is a straight vertical line on the center, with at least r clear above
// it, below the unit's outlet, and below it, above the room over the head.
void check_buffer_on_drop(const LinearHubFrame& f, const PathPlan& plan, int32_t glyph_top) {
    REQUIRE(f.has_buffer);
    REQUIRE(plan.active_route >= 0);
    const int32_t r = f.sensor_r;
    const int32_t half = buffer_control_height(f.hub_h) / 2;
    const float top = (float)(f.buffer_y - half);
    const float bottom = (float)(f.buffer_y + half);
    CAPTURE(f.output_y, f.buffer_y, half, glyph_top, r);
    // The gap above is never smaller than the gap below (they are equal under a hub; a
    // selector's jog can only push the buffer lower), and the one below holds the room over
    // the head where the bypass merges and the toolhead band sits.
    const int32_t above = f.buffer_y - half - f.output_y;
    const int32_t below = glyph_top - (f.buffer_y + half);
    CHECK(above >= below - 2);
    CHECK(below >= 3 * r);
    const pg::FilamentPath& path = plan.routes[plan.active_route].path;
    int covering = 0;
    for (int i = 0; i < path.count; ++i) {
        const pg::PathPoint a = seg_start(path.segs[i]);
        const pg::PathPoint b = seg_end(path.segs[i]);
        if (std::max(a.y, b.y) <= top || std::min(a.y, b.y) >= bottom)
            continue;
        CAPTURE(i, a.x, a.y, b.x, b.y);
        CHECK(path.segs[i].type == pg::PathSeg::LINE);
        CHECK(a.x == Catch::Approx((float)f.center_x).margin(0.01));
        CHECK(b.x == Catch::Approx((float)f.center_x).margin(0.01));
        ++covering;
    }
    CHECK(covering > 0);
}

} // namespace

TEST_CASE_METHOD(HubStackFixture, "HUB output run with a buffer reaches the toolhead unbroken",
                 "[filament-path][hub-stack]") {
    auto c = make(true, false);
    load(c, static_cast<int>(helix::PathSegment::NOZZLE),
         static_cast<int>(helix::PathSegment::OUTPUT));
    render(c);
    REQUIRE(c.data->hits.buffer_valid);
    REQUIRE(c.data->hits.hub_valid);

    LinearHubFrame f;
    const PathPlan& plan = plan_of(c, &f);
    REQUIRE(plan.active_route == 0);
    const Route& r = plan.routes[0];
    Stroke strokes[16];
    const int n = coalesce(r, strokes, 16);
    int errors = 0;
    for (int i = 0; i < n; ++i) {
        if (strokes[i].style.wall != TubeWall::Error)
            continue;
        ++errors;
        // One stroke from the hub's bottom edge, across the buffer box, to the
        // toolhead sensor, where the nozzle run carries on.
        const float y0 = seg_start(r.path.segs[strokes[i].first]).y;
        const float y1 = seg_end(r.path.segs[strokes[i].end - 1]).y;
        CHECK(y0 == Catch::Approx(c.data->hits.hub.y2).margin(0.5));
        CHECK(y0 < c.data->hits.buffer.y1);
        CHECK(y1 > c.data->hits.buffer.y2);
        CHECK(y1 == Catch::Approx(f.toolhead_y).margin(0.01));
        REQUIRE(strokes[i].end < r.path.count);
        CHECK(seg_start(r.path.segs[strokes[i].end]).y == Catch::Approx(y1).margin(0.01));
    }
    CHECK(errors == 1);
    check_contiguous(r.path);
    CHECK(seg_end(r.path.segs[r.path.count - 1]).y == Catch::Approx(inlet_y(c)).margin(0.01));
}

namespace {
/// Sets the toolhead style for one case and restores the previous one.
struct ScopedToolheadStyle {
    helix::ToolheadStyle previous;
    explicit ScopedToolheadStyle(helix::ToolheadStyle style)
        : previous(prepared().get_toolhead_style()) {
        helix::SettingsManager::instance().set_toolhead_style(style);
    }
    // The style lives in a subject; without one, set_toolhead_style() stores nothing.
    static helix::SettingsManager& prepared() {
        helix::SettingsManager::instance().init_subjects();
        return helix::SettingsManager::instance();
    }
    ~ScopedToolheadStyle() {
        helix::SettingsManager::instance().set_toolhead_style(previous);
    }
};
} // namespace

TEST_CASE_METHOD(HubStackFixture,
                 "HUB without a bypass stacks a hub with no buffer onto the toolhead",
                 "[filament-path][hub-stack]") {
    const auto style = GENERATE(helix::ToolheadStyle::DEFAULT, helix::ToolheadStyle::STEALTHBURNER,
                                helix::ToolheadStyle::A4T);
    ScopedToolheadStyle scoped(style);
    CAPTURE(static_cast<int>(style));

    SECTION("with a buffer, which keeps the hub at its place and stands centered under it") {
        auto c = make(true, false);
        load(c, static_cast<int>(helix::PathSegment::NOZZLE));
        render(c);
        REQUIRE((c.data->hits.hub_valid && c.data->hits.buffer_valid));
        CHECK(center_y(c.data->hits.hub) == Catch::Approx(ratio_y(c, kHubYRatio)).margin(1));
        LinearHubFrame f;
        const PathPlan& plan = plan_of(c, &f);
        const int32_t glyph_top = toolhead_top_y(f.nozzle_y, f.tool_scale);
        check_buffer_on_drop(f, plan, glyph_top);
        // Even gaps: the hub's outlet to the buffer, the buffer to the head.
        const int32_t half = buffer_control_height(f.hub_h) / 2;
        CHECK((f.buffer_y - half - f.output_y) ==
              Catch::Approx(glyph_top - (f.buffer_y + half)).margin(2));
    }
    SECTION("without a buffer") {
        auto c = make(false, false);
        load(c, static_cast<int>(helix::PathSegment::NOZZLE));
        render(c);
        REQUIRE(c.data->hits.hub_valid);
        CHECK(center_y(c.data->hits.hub) > ratio_y(c, kHubYRatio));
        const int32_t glyph_top =
            toolhead_top_y(c.data->path_cache.nozzle_y, c.data->path_cache.tool_scale);
        CHECK(c.data->hits.hub.y2 < glyph_top);
    }
}

// The OpenAMS unit view at 480x272: four lanes leave the spool box at y 180 into a canvas
// 66 px tall below it. Its sizes are that breakpoint's.
TEST_CASE_METHOD(HubStackFixture,
                 "HUB on a 480x272 canvas keeps room under its hub for the buffer above the head",
                 "[filament-path][hub-stack]") {
    const auto style = GENERATE(helix::ToolheadStyle::DEFAULT, helix::ToolheadStyle::STEALTHBURNER,
                                helix::ToolheadStyle::JABBERWOCKY, helix::ToolheadStyle::A4T);
    ScopedToolheadStyle scoped(style);
    const bool buffer = GENERATE(true, false);
    const bool bypass = GENERATE(false, true);
    CAPTURE(static_cast<int>(style), buffer, bypass);

    FilamentPathData d;
    d.topology = static_cast<int>(helix::PathTopology::HUB);
    d.slot_count = 4;
    d.theme.tube_gauge = 5;
    d.theme.sensor_radius = 4;
    d.theme.hub_width = 50;
    d.theme.extruder_scale = 8;
    for (int i = 0; i < 4; i++)
        d.slot_has_prep_sensor[i] = true;
    d.has_hub_sensor = true;
    d.has_toolhead_sensor = true;
    d.buffer_present = buffer;
    d.show_bypass = bypass;
    BaseGeometry g;
    g.x_off = 330;
    g.y_off = 194;
    g.width = 285;
    g.height = 66;
    g.slot_count = 4;
    for (int i = 0; i < 4; i++)
        g.slot_x[i] = 384 + 58 * i;
    g.center_x = 471;
    g.lane_entry_y = 180;

    const LinearHubFrame f = compute_linear_hub_frame(
        d, g, toolhead_top_y(linear_hub_nozzle_y(d, g), canvas_head_scale(d, g)));
    const int32_t r = d.theme.sensor_radius;
    const int32_t head_top = toolhead_top_y(f.nozzle_y, f.tool_scale);
    const int32_t inlet = path_toolhead_inlet(f.nozzle_y, f.tool_scale).y;
    const int32_t hub_bottom = f.hub_y + f.hub_h / 2;
    const int32_t buf_h = buffer_control_height(f.hub_h);
    CAPTURE(f.hub_y, f.hub_h, f.buffer_y, f.bypass_merge_y, f.toolhead_y, f.tool_scale, head_top,
            inlet);
    // The tube ends at the head's filament inlet.
    CHECK(f.inlet_y == inlet);
    // The buffer keeps its control's height, with a clear gap above and below it; the head
    // keeps a clear gap above it for the toolhead band, and a bypass merging under the hub a
    // radius clear of the box (the hub's own sensor stands inside it).
    CHECK(f.has_buffer == buffer);
    CHECK(hub_bottom + (buffer ? r + buf_h + r : (bypass ? r : 0)) + 2 * r <= inlet);
    if (buffer) {
        CHECK(f.buffer_y - buf_h / 2 >= hub_bottom + r);
        CHECK(f.buffer_y + buf_h / 2 + r + 2 * r <= head_top);
    }
    CHECK(f.toolhead_y + r <= head_top);
    CHECK(f.toolhead_y - r >= hub_bottom);
    // The bypass joins the trunk below the hub and buffer, clear of the head.
    if (bypass) {
        CHECK(f.bypass_merge_y <= head_top - 2 * r);
        CHECK(f.bypass_merge_y > (buffer ? f.buffer_y + buf_h / 2 : hub_bottom));
    }
    // The lanes still come down from the spool box into the hub on their bus.
    static PathPlan plan;
    plan_linear_hub(f, d, g, plan);
    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        const pg::FilamentPath& lane = plan.routes[i].path;
        for (int k = 1; k < lane.count; ++k)
            CHECK(std::hypot(seg_start(lane.segs[k]).x - seg_end(lane.segs[k - 1]).x,
                             seg_start(lane.segs[k]).y - seg_end(lane.segs[k - 1]).y) < 0.01);
        const pg::PathPoint end = seg_end(lane.segs[lane.count - 1]);
        CHECK(std::hypot(end.x - f.hub_bus[i].pts[2].x, end.y - f.hub_bus[i].pts[2].y) < 0.01);
        CHECK(end.y >= (float)g.lane_entry_y);
    }
}

// Every head, on canvases from the 480x272 unit view's up: the toolhead band stays above the
// head and the tube ends on the head's own filament inlet, never down over its face.
TEST_CASE_METHOD(HubStackFixture, "HUB tube ends on the head's inlet, its band above the head",
                 "[filament-path][hub-stack]") {
    const helix::ToolheadStyle styles[] = {helix::ToolheadStyle::DEFAULT,
                                           helix::ToolheadStyle::STEALTHBURNER,
                                           helix::ToolheadStyle::MINI_STEALTHBURNER,
                                           helix::ToolheadStyle::DRAGONBURNER,
                                           helix::ToolheadStyle::A4T,
                                           helix::ToolheadStyle::ANTHEAD,
                                           helix::ToolheadStyle::JABBERWOCKY,
                                           helix::ToolheadStyle::BAMBU,
                                           helix::ToolheadStyle::CREALITY_K1,
                                           helix::ToolheadStyle::CREALITY_K2,
                                           helix::ToolheadStyle::ENDER3,
                                           helix::ToolheadStyle::XOL,
                                           helix::ToolheadStyle::SNAPMAKER_U1,
                                           helix::ToolheadStyle::FLASHFORGE_AD5,
                                           helix::ToolheadStyle::FLASHFORGE_CREATOR5,
                                           helix::ToolheadStyle::ELEGOO_CENTAURI};
    helix::test::SampleChecks samples;
    size_t runs = 0;
    size_t trunk_segments = 0;
    for (const auto style : styles) {
        ScopedToolheadStyle scoped(style);
        for (const int32_t height : {66, 124, 253}) {
            for (const bool buffer : {true, false}) {
                for (const bool bypass : {false, true}) {
                    CAPTURE(static_cast<int>(style), height, buffer, bypass);
                    FilamentPathData d;
                    d.topology = static_cast<int>(helix::PathTopology::HUB);
                    d.slot_count = 4;
                    d.theme.tube_gauge = 5;
                    d.theme.sensor_radius = 4;
                    d.theme.hub_width = 50;
                    d.theme.extruder_scale = 8;
                    for (int i = 0; i < 4; i++)
                        d.slot_has_prep_sensor[i] = true;
                    d.has_hub_sensor = true;
                    d.has_toolhead_sensor = true;
                    d.buffer_present = buffer;
                    d.show_bypass = bypass;
                    BaseGeometry g;
                    g.width = 285;
                    g.height = height;
                    g.slot_count = 4;
                    for (int i = 0; i < 4; i++)
                        g.slot_x[i] = 54 + 58 * i;
                    g.center_x = 141;

                    const LinearHubFrame f = compute_linear_hub_frame(
                        d, g, toolhead_top_y(linear_hub_nozzle_y(d, g), canvas_head_scale(d, g)));
                    const int32_t head_top = toolhead_top_y(f.nozzle_y, f.tool_scale);
                    const helix::ui::ToolheadInlet inlet =
                        path_toolhead_inlet(f.nozzle_y, f.tool_scale);
                    CAPTURE(f.toolhead_y, f.nozzle_y, f.tool_scale, head_top, inlet.y);
                    const int label = static_cast<int>(style);
                    SAMPLE_CHECK(samples, f.toolhead_y + d.theme.sensor_radius <= head_top, label);
                    // The head stands where its inlet meets the tube's column.
                    SAMPLE_CHECK(samples, f.head_x == g.center_x + inlet.dx, label);

                    static PathPlan plan;
                    plan_linear_hub(f, d, g, plan);
                    SAMPLE_REQUIRE(samples, plan.trunk_route >= 0, label);
                    const pg::FilamentPath& trunk = plan.routes[plan.trunk_route].path;
                    SAMPLE_REQUIRE(samples, trunk.count > 0, label);
                    // The trunk runs down to the inlet and no further.
                    for (int k = 0; k < trunk.count; ++k)
                        SAMPLE_CHECK(samples, seg_end(trunk.segs[k]).y <= (float)inlet.y + 0.01f,
                                     label);
                    trunk_segments += static_cast<size_t>(trunk.count);
                    const pg::PathPoint end = seg_end(trunk.segs[trunk.count - 1]);
                    SAMPLE_CHECK(samples, end.x == Catch::Approx((float)g.center_x), label);
                    SAMPLE_CHECK(samples, end.y == Catch::Approx((float)inlet.y), label);
                    runs++;
                }
            }
        }
    }
    // 16 styles x 3 heights x buffer x bypass runs, six checks each, plus one per trunk segment.
    REQUIRE(runs == 16 * 3 * 2 * 2);
    samples.done(6 * runs + trunk_segments);
}

TEST_CASE_METHOD(HubStackFixture,
                 "HUB on the toolhead draws its output run from the hub's bottom edge",
                 "[filament-path][hub-stack]") {
    auto c = make(false, false);
    ui_filament_path_canvas_set_hub_on_toolhead(c.obj, true);
    load(c, static_cast<int>(helix::PathSegment::NOZZLE));
    render(c);
    const auto& route = c.data->path_cache.path;
    // The on-toolhead hub's bottom edge (its output Y) sits one stub above the
    // toolhead sensor row.
    const int32_t stub = std::max<int32_t>(10, static_cast<int32_t>(kCanvasH * 0.03f));
    const int32_t output_y = ratio_y(c, kToolheadYRatio) - stub;
    const int run = segment_starting_at(route, (float)output_y);
    // No output sensor dot sits under an on-toolhead hub: the tube leaves the
    // hub's bottom edge and runs into the glyph's inlet.
    REQUIRE(run >= 0);
    CHECK(route.segs[run].p0.x == Catch::Approx(route.segs[run].p1.x).margin(0.01));
    check_contiguous(route);
    CHECK(seg_end(route.segs[route.count - 1]).y == Catch::Approx(inlet_y(c)).margin(0.01));
}

TEST_CASE("A selector rail's carriage follows the active gate and keeps its place otherwise",
          "[filament-path][selector-rail]") {
    const int32_t slots[] = {100, 160, 220, 280};
    CHECK(rail_carriage_x(slots, 4, 2, 0, false) == 220);
    CHECK(rail_carriage_x(slots, 4, 2, 175, true) == 175); // mid-slide
    CHECK(rail_carriage_x(slots, 4, -1, 160, false) == 160);
    CHECK(rail_carriage_x(slots, 4, -2, 160, false) == 160);
    CHECK(rail_carriage_x(slots, 4, -1, 0, false) == 100); // never placed: rests at the first gate
    CHECK(rail_carriage_x(slots, 4, -1, 900, false) == 100);
}

TEST_CASE_METHOD(HubStackFixture, "Rail art replaces the bar, takes each lane to its gate",
                 "[filament-path][selector-rail]") {
    auto c = make(/*buffer=*/false, /*bypass=*/false, /*slots=*/4);
    ui_filament_path_canvas_set_topology(c.obj, 0);
    ui_filament_path_canvas_set_hub_callback(c.obj, [](lv_point_t, void*) {}, nullptr);
    load(c, static_cast<int>(helix::PathSegment::NOZZLE));
    ui_filament_path_canvas_set_active_slot(c.obj, -1);
    ui_filament_path_canvas_set_active_slot(c.obj, 2);
    render(c);
    REQUIRE((c.data->hits.hub_valid && !c.data->rail_drawn));
    const lv_area_t bar = c.data->hits.hub;
    const helix::ui::tray::UnitShell* ercf = helix::ui::tray::unit_shell_by_id("ercf_rail");
    REQUIRE(ercf != nullptr);
    CHECK(helix::ui::tray::unit_shell_face_art(*ercf, 5) == nullptr);
    const helix::ui::tray::RailFaceArt* art = helix::ui::tray::unit_shell_face_art(*ercf, 4);
    ui_filament_path_canvas_set_selector_rail(c.obj, ercf->id, art, true);
    render(c);
    LinearHubFrame f{};
    const PathPlan& plan = plan_of(c, &f);
    REQUIRE((art != nullptr && c.data->rail_drawn && f.rail.w > 0));
    CHECK(std::abs(f.rail.x + f.rail.w / 2 - f.center_x) <= 1);
    CHECK((f.rail.y > f.prep_y && f.rail.y + f.rail.h < ratio_y(c, kBufferYRatio)));
    CHECK((c.data->hits.hub.x1 == f.rail.x && c.data->hits.hub.y2 == f.rail.y + f.rail.h));
    const float in_y = (float)(f.rail.y + (int32_t)std::lround(art->inlet_y * f.rail.h));
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(passes(plan.routes[i].path, (float)rail_gate_x(*art, f.rail, i), in_y));
    }
    // The selected filament leaves under the carriage, standing at gate 2, clear of the art.
    CHECK((f.output_x == rail_outlet_x(*art, f.rail, 2) &&
           f.output_y >= f.rail.y + f.rail.h * 9 / 10));
    // A rail's buffer stands on the drop below the jog from its outlet to the center.
    ui_filament_path_canvas_set_buffer_info(c.obj, true, 0);
    render(c);
    const PathPlan& buffered = plan_of(c, &f);
    REQUIRE(c.data->hits.buffer_valid);
    check_buffer_on_drop(f, buffered, toolhead_top_y(f.nozzle_y, f.tool_scale));
    CHECK(center_y(c.data->hits.buffer) == Catch::Approx(f.buffer_y).margin(2));
    // Under a view scale the buffer rides on the selector art: no box on the trunk.
    ui_filament_path_canvas_set_view_scale(c.obj, helix::ui::path_view_scale(220, {4, 8}));
    render(c);
    plan_of(c, &f);
    REQUIRE(c.data->hits.buffer_valid);
    CHECK_FALSE(f.has_buffer);
    const lv_area_t& meter = c.data->hits.buffer;
    CHECK((meter.x1 >= f.rail.x && meter.x2 <= f.rail.x + f.rail.w));
    CHECK((meter.y1 >= f.rail.y && meter.y2 <= f.rail.y + f.rail.h));
    ui_filament_path_canvas_set_view_scale(c.obj, helix::ui::PathViewScale{});
    render(c);
    plan_of(c, &f);
    // A new selection slides the exit toward that gate's outlet, before any repaint.
    ui_filament_path_canvas_set_active_slot(c.obj, 3);
    CHECK(c.data->anim.output_x_target == rail_outlet_x(*art, f.rail, 3));

    BaseGeometry short_canvas = compute_base_geometry(c.obj, c.data);
    short_canvas.height = 120; // too short for the art: the bar comes back
    CHECK(rail_art_rect(*c.data, short_canvas).w == 0);

    // Art whose images are missing gives the whole layout back to the bar.
    ui_filament_path_canvas_set_selector_rail(c.obj, "no_such_unit", art, true);
    render(c);
    plan_of(c, &f);
    CHECK((!c.data->rail_drawn && f.rail.w == 0 && f.has_buffer));
    CHECK((c.data->hits.hub.y1 == bar.y1 && c.data->hits.hub.y2 == bar.y2));
}

namespace {
/// A four-lane hub with a buffer over a 480x272 unit view's canvas, too short for its stack.
void short_hub_canvas(FilamentPathData& d, BaseGeometry& g) {
    d.topology = static_cast<int>(helix::PathTopology::HUB);
    d.slot_count = 4;
    d.theme.tube_gauge = 5;
    d.theme.sensor_radius = 4;
    d.theme.hub_width = 50;
    d.theme.extruder_scale = 8;
    for (int i = 0; i < 4; i++) {
        d.slot_has_prep_sensor[i] = true;
        d.lane_band_drop[i] = 10;
    }
    d.has_hub_sensor = true;
    d.has_toolhead_sensor = true;
    d.buffer_present = true;
    g.x_off = 330;
    g.y_off = 194;
    g.width = 285;
    g.slot_count = 4;
    for (int i = 0; i < 4; i++)
        g.slot_x[i] = 384 + 58 * i;
    g.center_x = 471;
    g.lane_entry_y = 196;
    g.height = 66;
}

/// The path at @p height lays out its head at full size, its hub under its lanes' bus and,
/// where asked, holds its buffer.
bool full_size_at(const FilamentPathData& d, BaseGeometry g, int32_t height, bool with_buffer) {
    g.height = height;
    const LinearHubFrame f = compute_linear_hub_frame(
        d, g, toolhead_top_y(linear_hub_nozzle_y(d, g), canvas_head_scale(d, g)));
    // Under a view scale the head's full size is the scale's (grown on a hub), else the theme's.
    const int32_t full = d.view_hub_h > 0 ? canvas_head_scale(d, g) : d.theme.extruder_scale;
    return f.tool_scale == full && (!with_buffer || f.has_buffer) && hub_bus_fits(d, f);
}
} // namespace

TEST_CASE("The required height is the least that lays the path out at full size",
          "[filament-path][hub-stack][art-fit]") {
    FilamentPathData d;
    BaseGeometry g;
    short_hub_canvas(d, g);
    REQUIRE_FALSE(full_size_at(d, g, g.height, true));
    const int32_t need = linear_hub_required_height(d, g);
    CAPTURE(need);
    CHECK(need > g.height);
    CHECK(full_size_at(d, g, need, true));
    CHECK_FALSE(full_size_at(d, g, need - 1, true));
    // A canvas that already fits needs nothing more.
    g.height = need + 40;
    CHECK(linear_hub_required_height(d, g) == need + 40);
}

TEST_CASE("Under a view scale a squeezed canvas still learns the height its path needs",
          "[filament-path][hub-stack][art-fit]") {
    FilamentPathData d;
    BaseGeometry g;
    short_hub_canvas(d, g);
    d.view_hub_h = 22;
    d.view_cap_h = 16;
    d.buffer_in_hub = true;
    // A unit drawn too tall has left the path a sliver, far less than a quarter of its need.
    g.height = 30;
    const int32_t need = linear_hub_required_height(d, g);
    CAPTURE(need);
    CHECK(need > 4 * g.height);
    CHECK(full_size_at(d, g, need, false));
}

TEST_CASE("Under a view scale the lanes merge over a bus into a hub only as wide as its label",
          "[filament-path][hub-stack][art-fit][bus]") {
    FilamentPathData d;
    BaseGeometry g;
    short_hub_canvas(d, g);
    d.view_hub_h = 22;
    d.view_cap_h = 16;
    d.buffer_in_hub = true;
    g.height = linear_hub_required_height(d, g);
    const LinearHubFrame f = compute_linear_hub_frame(
        d, g, toolhead_top_y(linear_hub_nozzle_y(d, g), canvas_head_scale(d, g)));
    CHECK(f.hub_box_w == d.theme.hub_width);
    CHECK(f.hub_box_w < g.slot_x[3] - g.slot_x[0]);
    // Each lane drops straight down from its column onto the bus and runs along it to the
    // hub's near face, the hub standing on the bus at its center.
    REQUIRE(f.hub_face);
    const lv_area_t box = hub_box_drawn_area(d, g, f);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const auto& lane = f.hub_bus[i];
        CHECK(lane.pts[0].x == (float)g.slot_x[i]);
        CHECK(lane.pts[1].x == lane.pts[0].x);
        CHECK(lane.pts[1].y > lane.pts[0].y);
        CHECK(lane.pts[2].x == (float)(lane.pts[0].x < (float)f.center_x ? box.x1 : box.x2));
        CHECK(lane.pts[2].y == Catch::Approx((float)f.hub_y));
        CHECK(lane.pts[3].y == Catch::Approx((float)f.hub_y));
    }
}

TEST_CASE("Under a view scale a hub path keeps its runs under the unit short at every size",
          "[filament-path][hub-stack][art-fit]") {
    FilamentPathData d;
    BaseGeometry g;
    short_hub_canvas(d, g);
    d.view_hub_h = 17;
    d.view_cap_h = 13;
    d.buffer_in_hub = true;
    d.theme.tube_gauge = 4;
    d.theme.sensor_radius = 3;
    for (int i = 0; i < 4; i++)
        d.lane_band_drop[i] = 2;
    // 480x272's unit, 800x480's and 1280x720's, and the head's foot room at each.
    const auto [unit, want_foot] =
        GENERATE(std::pair{5.45f, 4}, std::pair{9.5f, 7}, std::pair{14.6f, 10});
    CAPTURE(unit);
    d.view_unit = unit;
    // Below the spool box's edge the lanes keep one tube and band straight before their row,
    // and still leave on the edge.
    const int32_t row = lanes_row_y(d, g);
    CHECK(row - g.lane_entry_y == 2 + d.theme.tube_gauge + kBandThickness);
    CHECK(lanes_leave_y(d, g) == g.lane_entry_y);

    g.height = linear_hub_required_height(d, g);
    const LinearHubFrame f = compute_linear_hub_frame(d, g);
    // Every corner's fillet fits on its legs: the drop, and the run along the bus to the hub.
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const auto& lane = f.hub_bus[i];
        CHECK(lane.pts[1].y - lane.pts[0].y >= kScaledFillet);
        CHECK(std::fabs(lane.pts[2].x - lane.pts[1].x) >= kScaledFillet);
    }
    // The head stands a little off the canvas bottom, more on a larger view.
    const int32_t foot = toolhead_glyph_bounds(0, f.nozzle_y, f.tool_scale).bottom;
    CHECK(foot == g.y_off + g.height - want_foot);
}

TEST_CASE(
    "The hub's output sensor stands on the hub box, and the trunk under it keeps its least length",
    "[filament-path][hub-stack]") {
    FilamentPathData d;
    BaseGeometry g;
    short_hub_canvas(d, g);
    d.view_hub_h = 22;
    d.view_cap_h = 16;
    d.buffer_in_hub = true;
    const bool bypass = GENERATE(false, true);
    const float unit = GENERATE(5.45f, 9.5f);
    CAPTURE(bypass, unit);
    d.show_bypass = bypass;
    d.view_unit = unit;
    g.height = linear_hub_required_height(d, g);
    const LinearHubFrame f = compute_linear_hub_frame(d, g);
    const lv_area_t hub = hub_box_area(d, g, f);
    static PathPlan plan;
    plan_linear_hub(f, d, g, plan);
    // The output sensor's band lies wholly inside the hub box, across its bottom edge's inside.
    int found = 0;
    for (int i = 0; i < plan.band_count; ++i) {
        const SensorBand& b = plan.bands[i];
        if (!b.on_box_edge || b.at.y < (float)hub.y1 || b.at.x != (float)f.output_x)
            continue;
        ++found;
        CAPTURE(b.at.y, hub.y1, hub.y2);
        const float half = (b.thickness > 0 ? b.thickness : kBandThickness) / 2.0f;
        CHECK(b.at.y - half >= (float)hub.y1);
        CHECK(b.at.y + half <= (float)hub.y2 + 0.5f);
    }
    CHECK(found == 1);
    // Below the hub the trunk runs its least length down to the head, with or without the
    // bypass merging into it: the least height asks for no more.
    const int32_t head_top = toolhead_top_y(f.nozzle_y, f.tool_scale);
    const int32_t least = (int32_t)(kHubTrunkHubs * (float)f.hub_h);
    CAPTURE(hub.y2, head_top, least);
    CHECK(head_top - f.output_y >= least);
    CHECK(head_top - f.output_y <= least + 2);
}

TEST_CASE("An empty hub output sensor reads as a dark inset on the hub box's edge",
          "[filament-path][hub-stack]") {
    const TubePalette pal{lv_color_hex(0x6A7080), lv_color_hex(0x3A8DFF), lv_color_hex(0xE04040),
                          lv_color_hex(0x1C1C1E), 4};
    SensorBand on_tube{};
    on_tube.state = BandState::Empty;
    SensorBand in_box = on_tube;
    in_box.thickness = kHubSensorThickness;
    // On a tube an empty band wears the idle wall; on the box, whose border is that grey too, it
    // is darker than the wall, toward the background.
    CHECK(lv_color_to_u32(band_color(on_tube, pal)) == lv_color_to_u32(pal.idle_wall));
    const lv_color_t inset = band_color(in_box, pal);
    CHECK(lv_color_luminance(inset) + 30 < lv_color_luminance(pal.idle_wall));
    // A loaded one keeps its filament's color wherever it stands.
    in_box.state = BandState::Loaded;
    in_box.fill = lv_color_hex(0x00FF00);
    CHECK(lv_color_to_u32(band_color(in_box, pal)) == lv_color_to_u32(in_box.fill));
}

TEST_CASE("Under a view scale per-lane paths keep their box-edge rule; a selector's head its foot",
          "[filament-path][hub-stack]") {
    FilamentPathData d;
    BaseGeometry g;
    short_hub_canvas(d, g);
    d.view_hub_h = 17;
    d.view_unit = 9.5f;
    d.theme.tube_gauge = 4;
    d.theme.sensor_radius = 3;
    g.height = 200;
    const int32_t cap = (d.theme.tube_gauge + 1) / 2;
    const int32_t one_stub = d.theme.tube_gauge + kBandThickness;
    const int32_t two_stub = 2 * d.theme.tube_gauge + kBandThickness;
    SECTION("PARALLEL and MIXED lanes hang from the box edge only with two tubes' room") {
        const bool mixed = GENERATE(false, true);
        CAPTURE(mixed);
        d.topology =
            static_cast<int>(mixed ? helix::PathTopology::MIXED : helix::PathTopology::PARALLEL);
        if (mixed)
            d.slot_is_hub_routed[0] = d.slot_is_hub_routed[1] = true;
        // A tool changer's heads grow into the room under an edge, which moves their sensor row
        // with it. Lanes packed closer than a head keep the heads at the view's size, so the
        // sensor row stands still while only the edge moves.
        if (!mixed)
            for (int i = 0; i < 4; i++)
                g.slot_x[i] = 384 + 12 * i;
        const auto rows = [&](int32_t entry) {
            g.lane_entry_y = entry;
            return mixed ? std::pair{compute_mixed_frame(d, g).entry_y,
                                     compute_mixed_frame(d, g).sensor_y}
                         : std::pair{parallel_rows(d, g).entry_y, parallel_rows(d, g).sensor_y};
        };
        const int32_t sensor = rows(INT32_MIN).second;
        // Room for one tube and band, not two: the lanes keep their own entry row.
        const int32_t short_edge = sensor - cap - one_stub - 1;
        CHECK(rows(short_edge).first != short_edge + cap);
        // Room for two: they hang from the edge.
        const int32_t edge = sensor - cap - two_stub - 1;
        CHECK(rows(edge).first == edge + cap);
    }
    SECTION("a tool changer's lanes keep the rule while their heads grow under the edge") {
        // Lanes far apart: the heads grow into the room the edge leaves, so each edge has its
        // own head and the rule's row is that layout's sensor row, measured from the canvas's
        // own entry row.
        d.topology = static_cast<int>(helix::PathTopology::PARALLEL);
        const int32_t own_entry = g.y_off + (int32_t)(g.height * kEntryYRatio);
        bool grew = false, hung = false, kept = false;
        for (int32_t e = own_entry; e <= g.y_off + g.height; ++e) {
            CAPTURE(e);
            g.lane_entry_y = e;
            const ParallelRows r = parallel_rows(d, g);
            grew |= r.tool_scale > d.theme.extruder_scale;
            const int32_t rule_row =
                own_entry + (int32_t)((r.toolhead_y - own_entry) * kParallelSensorFraction);
            const bool room = e + cap <= rule_row - two_stub;
            CHECK((r.entry_y == e + cap) == room);
            hung |= room;
            kept |= !room;
        }
        CHECK(grew);
        CHECK(hung);
        CHECK(kept);
    }
    SECTION("a LINEAR selector's head stands its foot off the canvas bottom") {
        d.topology = static_cast<int>(helix::PathTopology::LINEAR);
        const int32_t nozzle = linear_hub_nozzle_y(d, g);
        // 9.5 px to the unit: seven-tenths of a unit rounds to 7 px.
        CHECK(toolhead_glyph_bounds(0, nozzle, d.theme.extruder_scale).bottom ==
              g.y_off + g.height - 7);
    }
}

TEST_CASE("A path no taller canvas would help asks for no height past its own",
          "[filament-path][hub-stack][art-fit][buffer]") {
    FilamentPathData d;
    BaseGeometry g;
    short_hub_canvas(d, g);
    // A hub on the head, whose stub holds no buffer at any height and whose head fits; or a
    // head too large for any canvas.
    const bool head_hub = GENERATE(true, false);
    CAPTURE(head_hub);
    if (head_hub)
        d.hub_on_toolhead = true;
    else
        d.theme.extruder_scale = 4000;
    CHECK(linear_hub_required_height(d, g) == g.height);
}

TEST_CASE_METHOD(HubStackFixture,
                 "The buffer stands on the final vertical drop, never on a sideways run",
                 "[filament-path][buffer-drop]") {
    const int topology = GENERATE(0, 1); // a LINEAR selector bar, a HUB
    const bool bypass = GENERATE(false, true);
    const int32_t height = GENERATE(420, 260);
    CAPTURE(topology, bypass, height);
    auto c = make(/*buffer=*/true, bypass, /*slots=*/4);
    ui_filament_path_canvas_set_topology(c.obj, topology);
    lv_obj_set_size(c.obj, kCanvasW, height);
    load(c, static_cast<int>(helix::PathSegment::NOZZLE));
    render(c);
    REQUIRE(c.data->hits.buffer_valid);
    LinearHubFrame f;
    const PathPlan& plan = plan_of(c, &f);
    // The first lane's exit stands off the center, so a selector's filament jogs sideways.
    if (topology == 0)
        REQUIRE(f.output_x != f.center_x);
    check_buffer_on_drop(f, plan, toolhead_top_y(f.nozzle_y, f.tool_scale));
    // The selector rises to make the room; the head keeps its size.
    CHECK(f.tool_scale == c.data->theme.extruder_scale);
    if (bypass)
        CHECK(f.bypass_merge_y >= f.buffer_y + buffer_control_height(f.hub_h) / 2 + f.sensor_r);
    CHECK(center_y(c.data->hits.buffer) == Catch::Approx(f.buffer_y).margin(2));
}

TEST_CASE_METHOD(HubStackFixture,
                 "A pass-through unit's art stands above the hub or the tools, a lane per outlet",
                 "[filament-path][selector-rail]") {
    auto c = make(/*buffer=*/false, /*bypass=*/false, /*slots=*/4);
    load(c, static_cast<int>(helix::PathSegment::NOZZLE));
    const helix::ui::tray::UnitShell* htlf = helix::ui::tray::unit_shell_by_id("htlf");
    REQUIRE((htlf != nullptr && htlf->carriage_n == 0));
    const helix::ui::tray::RailFaceArt* art = helix::ui::tray::unit_shell_face_art(*htlf, 4);
    REQUIRE(art != nullptr);
    ui_filament_path_canvas_set_selector_rail(c.obj, htlf->id, art, false);
    render(c);

    // HUB: lanes bend in to their inlets, leave through their own outlets and run over a bus
    // into the hub.
    LinearHubFrame f{};
    const PathPlan& plan = plan_of(c, &f);
    REQUIRE(f.through.w > 0);
    CHECK((f.rail.w == 0 && !c.data->rail_drawn));
    CHECK((f.through.y > f.prep_band_y && f.hub_y - f.hub_h / 2 > f.through.y + f.through.h));
    const float in_y = (float)(f.through.y + (int32_t)std::lround(art->inlet_y * f.through.h));
    const float out_y = (float)(f.through.y + (int32_t)std::lround(art->outlet_y * f.through.h));
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const float out_x = (float)rail_outlet_x(*art, f.through, i);
        CHECK((f.hub_bus[i].pts[0].x == out_x && f.hub_bus[i].pts[0].y == out_y));
        CHECK(passes(plan.routes[i].path, (float)rail_gate_x(*art, f.through, i), in_y));
    }

    // MIXED: the lane sensors move below the art, and each lane enters its inlet and returns to
    // its own column.
    ui_filament_path_canvas_set_topology(c.obj, static_cast<int>(helix::PathTopology::MIXED));
    ui_filament_path_canvas_set_slot_hub_routed(c.obj, 2, true);
    ui_filament_path_canvas_set_slot_hub_routed(c.obj, 3, true);
    const BaseGeometry g = compute_base_geometry(c.obj, c.data);
    const MixedFrame m = compute_mixed_frame(*c.data, g);
    REQUIRE(m.through.w > 0);
    CHECK((m.sensor_y > m.through.y + m.through.h && m.hub_cy > m.sensor_y));
    PathPlan mixed;
    plan_mixed(m, *c.data, g, mixed);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const pg::FilamentPath& path = mixed.routes[i].path;
        CHECK(passes(path, (float)g.slot_x[i], (float)m.sensor_y));
        CHECK(passes(path, (float)rail_gate_x(*art, m.through, i),
                     (float)rail_inlet_y(*art, m.through)));
    }

    // A carriage rides LINEAR's bar; a unit without one feeds a hub from its outlets.
    using helix::PathTopology;
    for (bool carriage : {false, true})
        CHECK((unit_art_drawn(PathTopology::LINEAR, carriage) == carriage &&
               unit_art_drawn(PathTopology::HUB, carriage) != carriage &&
               unit_art_drawn(PathTopology::MIXED, carriage) != carriage &&
               !unit_art_drawn(PathTopology::PARALLEL, carriage)));
    // Beside a buffer and the bypass the face takes the selector's slot, its outlets run over a
    // bus into a hub below it, and the buffer stands on the drop under the hub.
    ui_filament_path_canvas_set_topology(c.obj, static_cast<int>(PathTopology::HUB));
    ui_filament_path_canvas_set_buffer_info(c.obj, true, 0);
    ui_filament_path_canvas_set_show_bypass(c.obj, true);
    render(c);
    const PathPlan& faced = plan_of(c, &f);
    REQUIRE((f.through.w > 0 && !c.data->rail_drawn));
    CHECK((!f.sync_on_output && f.through.y + f.through.h < f.hub_y - f.hub_h / 2 &&
           f.output_y < f.bypass_merge_y));
    check_buffer_on_drop(f, faced, toolhead_top_y(f.nozzle_y, f.tool_scale));
    CHECK(f.hub_bus[0].pts[0].x == (float)rail_outlet_x(*art, f.through, 0));
    // No room for the face: the hub alone.
    lv_obj_set_height(c.obj, 160);
    render(c);
    plan_of(c, &f);
    CHECK(f.through.w == 0);
}

TEST_CASE_METHOD(HubStackFixture,
                 "A unit's hub box reads presence only when the backend reports it",
                 "[filament-path][hub-stack]") {
    auto c = make(/*buffer=*/false, /*bypass=*/false, /*slots=*/4);
    render(c);
    LinearHubFrame f{};
    const int plain_bands = plan_of(c, &f).trunk_band_count;
    ui_filament_path_canvas_set_hub_sensor(c.obj, true, false);
    render(c);
    CHECK(plan_of(c, &f).trunk_band_count == plain_bands + 1);
}

TEST_CASE("A unit's combiner decides how its lanes reach one extruder", "[filament-path]") {
    using helix::PathTopology;
    using helix::ui::tray::Combiner;
    for (PathTopology one : {PathTopology::LINEAR, PathTopology::HUB}) {
        // Inside the unit or below it, the lanes meet in a hub box.
        CHECK((combined_topology(Combiner::Internal, false, one) == PathTopology::HUB &&
               combined_topology(Combiner::External, false, one) == PathTopology::HUB));
        // A sliding selector keeps its rail; one lane has nothing to merge.
        CHECK((combined_topology(Combiner::Internal, true, one) == one &&
               combined_topology(Combiner::Absent, false, one) == one));
    }
    // Lanes bound for separate tools keep their own drawing.
    for (PathTopology split : {PathTopology::PARALLEL, PathTopology::MIXED})
        CHECK((combined_topology(Combiner::External, false, split) == split &&
               combined_topology(Combiner::Internal, false, split) == split));
}

TEST_CASE_METHOD(HubStackFixture, "LINEAR never stacks its selector or buffer",
                 "[filament-path][hub-stack]") {
    auto c = make(true, false);
    ui_filament_path_canvas_set_topology(c.obj, 0);
    load(c, static_cast<int>(helix::PathSegment::NOZZLE));
    render(c);
    REQUIRE(c.data->hits.hub_valid);
    REQUIRE(c.data->hits.buffer_valid);
    // The selector butts against the prep sensors; the buffer stands on the drop under it.
    const int32_t hub_h = c.data->hits.hub.y2 - c.data->hits.hub.y1;
    CHECK(
        center_y(c.data->hits.hub) ==
        Catch::Approx(ratio_y(c, kPrepYRatio) + c.data->theme.sensor_radius + hub_h / 2).margin(1));
    LinearHubFrame f;
    const PathPlan& plan = plan_of(c, &f);
    check_buffer_on_drop(f, plan, toolhead_top_y(f.nozzle_y, f.tool_scale));
}

// A canvas too short to stack whose ratio hub place still stands under its lanes' bus.
constexpr int32_t kShortRatioH = 130;

TEST_CASE_METHOD(HubStackFixture,
                 "HUB keeps the ratio layout with the bypass shown or a canvas too short to stack",
                 "[filament-path][hub-stack]") {
    // The highest the frame's hub top may stand under its lanes' bus.
    const auto bus_top = [](const HubCanvas& c, const LinearHubFrame& f) {
        pg::MergeLaneIn starts[FilamentPathData::kMaxSlots];
        const int n = c.data->slot_count;
        for (int i = 0; i < n; ++i)
            starts[i] = {f.hub_bus[i].pts[0].x, f.hub_bus[i].pts[0].y};
        return (int32_t)std::ceil(hub_bus_top(*c.data, f, starts, n));
    };
    // Too short to stack: the stack would set the hub above its ratio place.
    const auto unstackable = [&](int32_t height) {
        auto c = make(false, false);
        lv_obj_set_size(c.obj, kCanvasW, height);
        load(c, static_cast<int>(helix::PathSegment::NOZZLE));
        render(c);
        REQUIRE(c.data->hits.hub_valid);
        return c;
    };
    const auto stackable = [&](const HubCanvas& c, int32_t height) {
        const int32_t hub_h = (int32_t)(height * kHubHeightRatio);
        const int32_t gap = hub_h / 2 + 2 * c.data->theme.sensor_radius;
        const BaseGeometry g = compute_base_geometry(c.obj, c.data);
        const int32_t glyph_top =
            toolhead_top_y(linear_hub_nozzle_y(*c.data, g), canvas_head_scale(*c.data, g));
        return glyph_top - 2 * gap - hub_h / 2 > ratio_y(c, kHubYRatio);
    };
    // The canvas heights, too short to stack, where the bus fits under the canvas's own height
    // (@p fits) or asks for more: the theme sizes them, so they are found, not fixed.
    // @p wanted picks among them by the frame laid out there.
    const auto short_height = [&](bool fits, auto&& wanted) {
        for (int32_t h = 30; h <= 240; h += 2) {
            auto c = unstackable(h);
            const BaseGeometry g = compute_base_geometry(c.obj, c.data);
            const bool holds = linear_hub_required_height(*c.data, g) == h;
            const bool stacks = stackable(c, h);
            LinearHubFrame f;
            plan_of(c, &f);
            const bool picked = wanted(c, f);
            lv_obj_delete(c.obj);
            if (!stacks && holds == fits && picked)
                return h;
        }
        return -1;
    };

    SECTION("the bypass shown, the bus fitting over the ratio place: the hub stands there") {
        auto shown = make(true, true);
        load(shown, static_cast<int>(helix::PathSegment::NOZZLE));
        render(shown);
        REQUIRE((shown.data->hits.hub_valid && shown.data->hits.buffer_valid));
        LinearHubFrame sf;
        const PathPlan& splan = plan_of(shown, &sf);
        REQUIRE(bus_top(shown, sf) <= ratio_y(shown, kHubYRatio) - sf.hub_h / 2);
        CHECK_FALSE(sf.hub_stacked);
        CHECK(center_y(shown.data->hits.hub) ==
              Catch::Approx(ratio_y(shown, kHubYRatio)).margin(1));
        check_buffer_on_drop(sf, splan, toolhead_top_y(sf.nozzle_y, sf.tool_scale));
    }
    SECTION("too short to stack, its ratio place over the bus: the hub stands on the bus") {
        // Heights this short ask for more (the head's room), and lay the hub out all the same.
        const int32_t h = short_height(false, [&](const HubCanvas& at, const LinearHubFrame& f) {
            return bus_top(at, f) > ratio_y(at, kHubYRatio) - f.hub_h / 2 &&
                   f.hub_y - f.hub_h / 2 >= bus_top(at, f);
        });
        REQUIRE(h > 0);
        auto c = unstackable(h);
        LinearHubFrame f;
        plan_of(c, &f);
        const int32_t top = f.hub_y - f.hub_h / 2;
        CAPTURE(bus_top(c, f), top);
        REQUIRE(bus_top(c, f) > ratio_y(c, kHubYRatio) - f.hub_h / 2);
        CHECK_FALSE(f.hub_stacked);
        CHECK(top == bus_top(c, f));
        CHECK(c.data->hits.hub.y1 == top - (f.hub_face ? f.hub_face->reach() : 0));
    }
    SECTION("too short even for the bus: the canvas asks for the height that holds it") {
        const int32_t h = short_height(false, [&](const HubCanvas& at, const LinearHubFrame& f) {
            return f.hub_y - f.hub_h / 2 < bus_top(at, f);
        });
        REQUIRE(h > 0);
        auto c = unstackable(h);
        LinearHubFrame f;
        plan_of(c, &f);
        CAPTURE(bus_top(c, f), f.hub_y - f.hub_h / 2);
        REQUIRE(f.hub_y - f.hub_h / 2 < bus_top(c, f));
        const BaseGeometry g = compute_base_geometry(c.obj, c.data);
        CHECK(linear_hub_required_height(*c.data, g) > h);
    }
}

// Each expected top restates its renderer's top edge in src/rendering/nozzle_renderer_*.cpp
// at nozzle_y 300, extruder scale 10; a renderer change and its constant change together.
TEST_CASE_METHOD(HubStackFixture, "toolhead_top_y matches each renderer's top edge",
                 "[filament-path][hub-stack]") {
    struct Case {
        helix::ToolheadStyle style;
        int32_t top;
    };
    const Case c = GENERATE(
        // Bambu body: 40 tall, cap 4 over a 4 bevel, iso depth 6 -> 300 - 20 - 8 - 3
        Case{helix::ToolheadStyle::DEFAULT, 269},
        // The baked head's top edge
        Case{helix::ToolheadStyle::A4T, 256},
        // The baked head's top edge
        Case{helix::ToolheadStyle::STEALTHBURNER, 261},
        // The baked head's top edge
        Case{helix::ToolheadStyle::JABBERWOCKY, 251},
        // The baked head's top edge
        Case{helix::ToolheadStyle::ANTHEAD, 259},
        // The baked head's top edge
        Case{helix::ToolheadStyle::CREALITY_K1, 267},
        // The baked head's top edge
        Case{helix::ToolheadStyle::CREALITY_K2, 255});
    ScopedToolheadStyle scoped(c.style);
    CAPTURE(static_cast<int>(c.style));
    REQUIRE(helix::SettingsManager::instance().get_effective_toolhead_style() == c.style);
    CHECK(toolhead_top_y(300, 10) == c.top);
}

// The AMS panel's path canvas height (ctl geom) and the theme's extruder scale
// there, LV_MAX(8, space_md), at 480x272 and 800x480.
TEST_CASE_METHOD(HubStackFixture,
                 "Every toolhead's glyph stays on the path canvas at 480x272 and 800x480",
                 "[filament-path][hub-stack][toolhead-fit]") {
    const auto bp =
        GENERATE(std::pair<int32_t, int32_t>{119, 8}, std::pair<int32_t, int32_t>{262, 10});
    const int style_id = GENERATE(range(1, helix::kLastToolheadStyle + 1));
    ScopedToolheadStyle scoped(static_cast<helix::ToolheadStyle>(style_id));
    REQUIRE(static_cast<int>(helix::SettingsManager::instance().get_effective_toolhead_style()) ==
            style_id);
    FilamentPathData d;
    d.theme.extruder_scale = bp.second;
    BaseGeometry g;
    g.height = bp.first;
    const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, linear_hub_nozzle_y(d, g), bp.second);
    CAPTURE(style_id, bp.first, b.top, b.bottom);
    CHECK(b.top >= 0);
    CHECK(b.bottom < bp.first);
}

TEST_CASE_METHOD(HubStackFixture,
                 "Art in the selector's slot keeps the hub below it when a tall head lifts the hub",
                 "[filament-path][selector-rail]") {
    // Tall enough for the art in the selector's slot, too short for it above the hub, with a
    // head big enough that the hub must rise to keep room under it. The art took the buffer,
    // so that room has no buffer in it, and the hub rises no further than the art's foot.
    auto c = make(/*buffer=*/true, /*bypass=*/false, /*slots=*/4);
    load(c, static_cast<int>(helix::PathSegment::NOZZLE));
    const helix::ui::tray::UnitShell* htlf = helix::ui::tray::unit_shell_by_id("htlf");
    REQUIRE(htlf != nullptr);
    const helix::ui::tray::RailFaceArt* art = helix::ui::tray::unit_shell_face_art(*htlf, 4);
    REQUIRE(art != nullptr);
    ui_filament_path_canvas_set_selector_rail(c.obj, htlf->id, art, false);
    lv_obj_set_height(c.obj, 268);
    render(c);
    c.data->theme.extruder_scale = 18;

    LinearHubFrame f{};
    plan_of(c, &f);
    REQUIRE(f.through.w > 0);
    REQUIRE((!f.has_buffer && f.sync_on_output));
    CHECK(f.hub_y - f.hub_h / 2 > f.through.y + f.through.h);
    const float outlet_y = (float)rail_outlet_y(*art, f.through);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(f.hub_bus[i].pts[0].y == outlet_y);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "A sheared piece moves each column by the slope, painted once per key",
                 "[filament-path][hub-stack]") {
    // A 21x11 piece about column 110 holding one level row at its row 5, sheared 0.25 px per px.
    lv_draw_buf_t* target = lv_draw_buf_create(200, 120, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(target);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, target);
    int paints = 0;
    const ShearedPiece::Paint row = [&](lv_layer_t* l, const lv_area_t& a) {
        ++paints;
        lv_draw_fill_dsc_t fill;
        lv_draw_fill_dsc_init(&fill);
        fill.color = lv_color_white();
        const lv_area_t line = {a.x1, a.y1 + 5, a.x2, a.y1 + 5};
        lv_draw_fill(l, &fill, &line);
    };
    ShearedPiece piece;
    const auto draw = [&](uint64_t key, float slope) {
        lv_layer_t layer;
        lv_canvas_init_layer(canvas, &layer);
        piece.draw(&layer, key, {100, 50, 120, 60}, 110, slope, row);
        lv_canvas_finish_layer(canvas, &layer);
    };
    draw(1, 0.25f);
    const lv_draw_buf_t* img = piece.image();
    REQUIRE(img);
    CHECK((img->header.w == 21 && piece.image_top() == 3 && img->header.h == 11 + 3 + 3));
    // Each column's row, read as the alpha-weighted mean of its pixels, falls by the slope to the
    // nearest whole row.
    int32_t wrong_x = -1;
    float wrong_row = 0.0f;
    for (int32_t x = 0; x < 21 && wrong_x < 0; ++x) {
        float sum = 0.0f, weight = 0.0f;
        for (int32_t y = 0; y < (int32_t)img->header.h; ++y) {
            const float a = (float)static_cast<const uint8_t*>(lv_draw_buf_goto_xy(img, x, y))[3];
            sum += a * (float)y;
            weight += a;
        }
        const float want = 5.0f + 3.0f + (float)std::lround(0.25f * (float)(x - 10));
        if (weight <= 0.0f || std::fabs(sum / weight - want) > 0.05f) {
            wrong_x = x;
            wrong_row = weight > 0.0f ? sum / weight : -1.0f;
        }
    }
    CAPTURE(wrong_row);
    CHECK(wrong_x == -1);

    // An unchanged key draws the image it has; a new slope or key paints and shears again.
    draw(1, 0.25f);
    CHECK((piece.builds() == 1 && paints == 1));
    draw(1, 0.2f);
    CHECK((piece.builds() == 2 && paints == 2));
    draw(2, 0.2f);
    CHECK((piece.builds() == 3 && paints == 3));
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(target);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "A bypass tube into its spool's side stops just short of the spool's drawn rim",
                 "[filament-path][hub-stack][bypass]") {
    // 800 and 480 wide, the tube idle and feeding (haloed).
    const int32_t width = GENERATE(800, 480);
    const bool active = GENERATE(false, true);
    CAPTURE(width, active);
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, width, width / 2);
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_slot_width(w, width / 8);
    ui_filament_path_canvas_set_slot_overlap(w, 0);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_show_bypass(w, true);
    ui_filament_path_canvas_set_bypass_active(w, active);
    const int32_t spool = width / 10;
    const int32_t cx = width * 3 / 4;
    // The spool's rim at the merge line stands 6 px inside its card's side.
    const int32_t card_left = cx - helix::ui::bypass_spool_box_size(spool) / 2;
    const int32_t rim = card_left + 6;
    helix::ui::filament_path_set_bypass_spot(w, cx, spool, true, rim);
    lv_obj_update_layout(test_screen());
    process_lvgl(120);
    const FilamentPathData* d = get_data(w);
    int32_t merge_y = 0;
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(w, nullptr, &merge_y));
    lv_area_t pc;
    lv_obj_get_coords(w, &pc);
    const lv_draw_buf_t* buf = d->layers.overlay_buf;
    REQUIRE(buf);
    const int32_t bx = d->layers.painted_x;
    const int32_t by = pc.y2 - (int32_t)buf->header.h + 1;
    const int32_t half = (helix::ui::filament_path_tube_width(w) + 1) / 2;
    // The tube's last painted pixel across its rows, the rim's column taken from the canvas.
    int32_t tube_right = INT32_MIN;
    for (int32_t y = merge_y - half; y <= merge_y + half; ++y)
        for (int32_t x = pc.x1 + rim + 10; x >= pc.x1 + card_left - 40 && x > tube_right; --x) {
            if (x - bx < 0 || x - bx >= (int32_t)buf->header.w || y - by < 0 ||
                y - by >= (int32_t)buf->header.h)
                continue;
            if (static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x - bx, y - by))[3] > 0) {
                tube_right = x;
                break;
            }
        }
    CAPTURE(tube_right, pc.x1 + rim);
    REQUIRE(tube_right != INT32_MIN);
    CHECK(tube_right < pc.x1 + rim);
    CHECK(pc.x1 + rim - tube_right <= 3);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "A route's tube is open where it meets a part: its own ends and a box it goes into",
    "[filament-path][hub-stack][stroker]") {
    lv_draw_buf_t* buf = lv_draw_buf_create(60, 120, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    REQUIRE(buf);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    // Down a column: an empty run from y = 20, a filled run to y = 60, then hidden in a box.
    static PathPlan plan;
    reset_plan(plan);
    Route& r = plan.routes[plan.route_count++];
    r.path.clear();
    const lv_color_t fil = lv_color_hex(0xE53935);
    const lv_color_t bg = lv_color_black();
    append_line(r, 30, 20, 30, 40, SpanStyle{TubeWall::Plain, bg, false, true});
    append_line(r, 30, 40, 30, 60, SpanStyle{TubeWall::Plain, fil, true, true});
    append_line(r, 30, 60, 30, 90, SpanStyle{TubeWall::Plain, fil, true, false});
    const TubePalette pal{lv_color_white(), lv_color_white(), lv_color_white(), bg, 9};
    lv_canvas_fill_bg(canvas, lv_color_black(), LV_OPA_TRANSP);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    paint_tubes(&layer, plan, pal, /*simple=*/true);
    lv_canvas_finish_layer(canvas, &layer);
    const auto painted_rows = [&](int32_t y1, int32_t y2) {
        for (int32_t y = y1; y <= y2; ++y)
            for (int32_t x = 20; x <= 40; ++x)
                if (static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, x, y))[3] > 0)
                    return true;
        return false;
    };
    // Nothing past the route's start, nor past where it goes into the box.
    CHECK_FALSE(painted_rows(0, 19));
    CHECK_FALSE(painted_rows(61, 119));
    // The tube runs whole between them.
    CHECK(painted_rows(20, 20));
    CHECK(painted_rows(59, 59));
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}
