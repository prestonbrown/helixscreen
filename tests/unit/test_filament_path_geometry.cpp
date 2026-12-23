// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "ams_path_sensors.h"
#include "filament_path_geometry.h"
#include "lvgl/lvgl.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::pathgeo;

namespace {

constexpr float PI = 3.14159265358979323846f;

float dist(const PathPoint& a, const PathPoint& b) {
    float dx = a.x - b.x;
    float dy = a.y - b.y;
    return std::sqrt(dx * dx + dy * dy);
}

// Tangent of the LAST segment at its endpoint (where it meets the next seg),
// pointing forward (direction of increasing arc length).
PathPoint seg_end_tangent(const PathSeg& s) {
    if (s.type == PathSeg::LINE) {
        float dx = s.p1.x - s.p0.x;
        float dy = s.p1.y - s.p0.y;
        float len = std::sqrt(dx * dx + dy * dy);
        return {dx / len, dy / len};
    }
    // ARC: tangent at end angle, in direction of sweep.
    float end_angle = s.start_angle + s.sweep;
    float sgn = (s.sweep >= 0.0f) ? 1.0f : -1.0f;
    // d/dt (cos, sin) = (-sin, cos); multiply by sign of sweep for direction.
    return {-std::sin(end_angle) * sgn, std::cos(end_angle) * sgn};
}

PathPoint seg_start_tangent(const PathSeg& s) {
    if (s.type == PathSeg::LINE) {
        float dx = s.p1.x - s.p0.x;
        float dy = s.p1.y - s.p0.y;
        float len = std::sqrt(dx * dx + dy * dy);
        return {dx / len, dy / len};
    }
    float sgn = (s.sweep >= 0.0f) ? 1.0f : -1.0f;
    return {-std::sin(s.start_angle) * sgn, std::cos(s.start_angle) * sgn};
}

PathPoint seg_start_point(const PathSeg& s) {
    if (s.type == PathSeg::LINE)
        return s.p0;
    return {s.center.x + s.radius * std::cos(s.start_angle),
            s.center.y + s.radius * std::sin(s.start_angle)};
}

PathPoint seg_end_point(const PathSeg& s) {
    if (s.type == PathSeg::LINE)
        return s.p1;
    float a = s.start_angle + s.sweep;
    return {s.center.x + s.radius * std::cos(a), s.center.y + s.radius * std::sin(a)};
}

} // namespace

// Endpoint chaining only (positions match end-to-end). Used for paths whose
// joints are intentionally corners (the 45-degree jog).
static void check_positions(const FilamentPath& p, float x0, float y0, float x1, float y1) {
    REQUIRE(p.count >= 1);
    PathPoint start = seg_start_point(p.segs[0]);
    PathPoint end = seg_end_point(p.segs[p.count - 1]);
    REQUIRE(start.x == Catch::Approx(x0).margin(1e-3));
    REQUIRE(start.y == Catch::Approx(y0).margin(1e-3));
    REQUIRE(end.x == Catch::Approx(x1).margin(1e-3));
    REQUIRE(end.y == Catch::Approx(y1).margin(1e-3));
    for (int i = 0; i + 1 < p.count; ++i) {
        PathPoint prevEnd = seg_end_point(p.segs[i]);
        PathPoint nextStart = seg_start_point(p.segs[i + 1]);
        INFO("joint " << i << " positions");
        REQUIRE(dist(prevEnd, nextStart) < 1e-3f);
    }
}

static void check_continuity_and_endpoints(const FilamentPath& p, float x0, float y0, float x1,
                                           float y1) {
    REQUIRE(p.count >= 1);

    // Path starts at (x0,y0) and ends at (x1,y1).
    PathPoint start = seg_start_point(p.segs[0]);
    PathPoint end = seg_end_point(p.segs[p.count - 1]);
    REQUIRE(start.x == Catch::Approx(x0).margin(1e-3));
    REQUIRE(start.y == Catch::Approx(y0).margin(1e-3));
    REQUIRE(end.x == Catch::Approx(x1).margin(1e-3));
    REQUIRE(end.y == Catch::Approx(y1).margin(1e-3));

    // Each joint: prev endpoint == next start point, prev end tangent == next start tangent.
    for (int i = 0; i + 1 < p.count; ++i) {
        PathPoint prevEnd = seg_end_point(p.segs[i]);
        PathPoint nextStart = seg_start_point(p.segs[i + 1]);
        INFO("joint " << i << " positions");
        REQUIRE(dist(prevEnd, nextStart) < 1e-3f);

        PathPoint prevT = seg_end_tangent(p.segs[i]);
        PathPoint nextT = seg_start_tangent(p.segs[i + 1]);
        INFO("joint " << i << " tangents: prev(" << prevT.x << "," << prevT.y << ") next("
                      << nextT.x << "," << nextT.y << ")");
        REQUIRE(prevT.x == Catch::Approx(nextT.x).margin(1e-3));
        REQUIRE(prevT.y == Catch::Approx(nextT.y).margin(1e-3));
    }
}

TEST_CASE("route_orthogonal joins its ends over every dx and dy", "[filament-path][geometry]") {
    struct Row {
        const char* name;
        float x0, y0, x1, y1, fillet_r;
        int segs;
        float arc_radius; // 0 for a route of straight lines only
        bool tangent;     // false where the joints are corners
    };
    const Row rows[] = {
        {"down and right", 0, 0, 100, 200, 20, 5, 20, true},
        {"down and left", 100, 0, 0, 200, 20, 5, 20, true},
        {"fillet cut to half of dx", 0, 0, 40, 200, 1000, 4, 20, true},
        {"fillet cut to half of dy", 0, 0, 400, 30, 1000, 3, 15, true},
        {"dx too narrow to turn", 10, 0, 11, 200, 20, 1, 0, true},
        {"drop too small to fillet", 0, 0, 50, 2, 20, 3, 0, false},
        {"level", 0, 100, 50, 100, 20, 1, 0, true},
        {"rising", 0, 100, 50, 50, 20, 1, 0, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        FilamentPath p;
        route_orthogonal(p, row.x0, row.y0, row.x1, row.y1, row.fillet_r);
        REQUIRE(p.count == row.segs);
        for (int i = 0; i < p.count; ++i) {
            if (p.segs[i].type == PathSeg::ARC)
                CHECK(p.segs[i].radius == Catch::Approx(row.arc_radius).margin(1e-3));
        }
        if (row.tangent)
            check_continuity_and_endpoints(p, row.x0, row.y0, row.x1, row.y1);
        else
            check_positions(p, row.x0, row.y0, row.x1, row.y1);
    }
}

TEST_CASE("route_polyline_filleted rounds each turn and keeps the path joined",
          "[filament-path][geometry]") {
    struct Row {
        const char* name;
        PathPoint pts[4];
        int n;
        float fillet_r;
        int arcs;
        float first_sweep_sign; // + clockwise on screen, 0 where there is no arc
        bool tangent;           // false where a corner stays sharp
    };
    const Row rows[] = {
        {"bend right", {{0, 0}, {100, 0}, {150, 50}}, 3, 15, 1, 1, true},
        {"bend left", {{0, 0}, {100, 0}, {150, -50}}, 3, 15, 1, -1, true},
        {"huge fillet on a short leg",
         {{0, 0}, {100, 0}, {110, 20}, {110, 120}},
         4,
         1000,
         2,
         1,
         true},
        {"straight through", {{0, 0}, {50, 0}, {100, 0}}, 3, 15, 0, 0, true},
        // A repeated waypoint leaves the corner sharp; the route must still go round it.
        {"repeated waypoint", {{0, 0}, {100, 0}, {100, 0}, {100, 100}}, 4, 15, 0, 0, false},
        {"two points", {{0, 0}, {100, 50}}, 2, 15, 0, 0, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        FilamentPath p;
        route_polyline_filleted(p, row.pts, row.n, row.fillet_r);
        const PathPoint from = row.pts[0];
        const PathPoint to = row.pts[row.n - 1];
        if (row.tangent)
            check_continuity_and_endpoints(p, from.x, from.y, to.x, to.y);
        else
            check_positions(p, from.x, from.y, to.x, to.y);
        int arcs = 0;
        for (int i = 0; i < p.count; ++i) {
            if (p.segs[i].type != PathSeg::ARC)
                continue;
            if (arcs++ == 0)
                CHECK(p.segs[i].sweep * row.first_sweep_sign > 0.0f);
            CHECK(p.segs[i].radius > 0.0f);
            CHECK(std::isfinite(p.segs[i].radius));
        }
        CHECK(arcs == row.arcs);
        if (!row.tangent) {
            float along = 0.0f;
            CHECK(path_project(p, row.pts[1], &along) == Catch::Approx(100.0f).margin(0.01f));
            CHECK(along == Catch::Approx(0.0f).margin(0.01f));
        }
    }
}

TEST_CASE("build_merge_bus drops every lane onto one sloped bus into the hub, never climbing",
          "[filament-path][geometry][bus]") {
    // With an 8 px fillet a corner keeps a 12 px leg and a lane drops 18 px onto the bus.
    struct Row {
        const char* name;
        std::vector<MergeLaneIn> lanes;
        float hub_cx, hub_top, min_drop, slope;
        std::vector<float> bus_y; // where each lane meets the bus
        float end_bus_y, end_y;   // over the hub, then into it
    };
    const Row rows[] = {
        {"level outlets",
         {{20, 0}, {60, 0}, {140, 0}, {180, 0}},
         100,
         30,
         0,
         0.0f,
         {18, 18, 18, 18},
         18,
         30},
        {"stepped outlets",
         {{20, 0}, {60, 10}, {100, 20}, {140, 30}},
         80,
         45,
         0,
         0.25f,
         {18, 28, 38, 48},
         33,
         45},
        {"one lane over the hub", {{50, 5}}, 50, 100, 0, 0.0f, {23}, 23, 100},
        {"one lane beside the hub", {{50, 5}}, 80, 100, 0, 0.0f, {23}, 23, 100},
        {"eight lanes",
         {{10, 0}, {60, 5}, {110, 10}, {160, 15}, {210, 20}, {260, 25}, {310, 30}, {360, 35}},
         185,
         60,
         0,
         0.1f,
         {18, 23, 28, 33, 38, 43, 48, 53},
         35.5f,
         60},
        {"a middle lane below the outer two",
         {{0, 0}, {50, 30}, {100, 10}},
         50,
         100,
         0,
         0.1f,
         {43, 48, 53},
         48,
         100},
        {"the same with room for a load band",
         {{0, 0}, {50, 30}, {100, 10}},
         50,
         100,
         24,
         0.1f,
         {49, 54, 59},
         54,
         100},
        {"hub high: the drops shorten",
         {{0, 0}, {50, 0}, {100, 0}},
         50,
         24,
         0,
         0.0f,
         {12, 12, 12},
         12,
         24},
        {"hub over the lanes' row", {{0, 0}, {50, 0}, {100, 0}}, 50, -5, 0, 0.0f, {0, 0, 0}, 0, 0},
        {"hub high on a sloped bus", {{0, 0}, {100, 20}}, 50, 30, 0, 0.2f, {8, 28}, 18, 30},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const int n = static_cast<int>(row.lanes.size());
        CHECK(merge_bus_slope(row.lanes.data(), n) == Catch::Approx(row.slope));
        MergeLaneOut out[8];
        build_merge_bus(row.lanes.data(), n, row.hub_cx, row.hub_top, 8.0f, out, row.min_drop);
        for (int i = 0; i < n; ++i) {
            CAPTURE(i);
            const MergeLaneIn& in = row.lanes[i];
            const PathPoint want[4] = {{in.slot_x, in.start_y},
                                       {in.slot_x, row.bus_y[i]},
                                       {row.hub_cx, row.end_bus_y},
                                       {row.hub_cx, row.end_y}};
            for (int k = 0; k < 4; ++k) {
                CAPTURE(k);
                CHECK(out[i].pts[k].x == Catch::Approx(want[k].x));
                CHECK(out[i].pts[k].y == Catch::Approx(want[k].y).margin(1e-3));
            }
        }
    }
    // The hub top that lets every lane drop in full.
    CHECK(merge_bus_hub_top(rows[0].lanes.data(), 4, 100.0f, 8.0f) == Catch::Approx(30.0f));
    CHECK(merge_bus_hub_top(rows[1].lanes.data(), 4, 80.0f, 8.0f) == Catch::Approx(45.0f));
    const MergeLaneIn stacked[2] = {{40.0f, 0.0f}, {40.0f, 30.0f}};
    CHECK(merge_bus_slope(stacked, 2) == 0.0f);
    CHECK(merge_bus_slope(nullptr, 0) == 0.0f);
}

namespace {

float dash_length(const std::vector<DashPiece>& pieces, int dash) {
    float len = 0.0f;
    for (const DashPiece& p : pieces)
        if (p.dash == dash)
            len += dist(p.a, p.b);
    return len;
}

int dash_count(const std::vector<DashPiece>& pieces) {
    return pieces.empty() ? 0 : pieces.back().dash + 1;
}

} // namespace

TEST_CASE("dash_polyline keeps one dash phase along the whole path",
          "[filament-path][geometry][dash]") {
    // 13 across, 21 down, 24 across: 58 long. Dash k covers [8k, 8k + 5] by arc length.
    const PathPoint pts[4] = {{0, 0}, {13, 0}, {13, 21}, {37, 21}};
    const auto d = dash_polyline(pts, 4, 5.0f, 3.0f);
    REQUIRE(dash_count(d) == 8);
    for (int i = 0; i < 7; ++i) {
        CAPTURE(i);
        CHECK(dash_length(d, i) == Catch::Approx(5.0f));
    }
    // The last dash is clipped where the path ends.
    CHECK(dash_length(d, 7) == Catch::Approx(2.0f));
    CHECK(d.back().b.x == Catch::Approx(37.0f));
    CHECK(d.back().b.y == Catch::Approx(21.0f));
    // Dash 2 starts 3 down the second segment: the gap over the bend is not restarted.
    const auto second =
        std::find_if(d.begin(), d.end(), [](const DashPiece& p) { return p.dash == 2; });
    REQUIRE(second != d.end());
    CHECK(second->a.x == Catch::Approx(13.0f));
    CHECK(second->a.y == Catch::Approx(3.0f));
    // Dash 4 straddles the second bend as two pieces.
    CHECK(std::count_if(d.begin(), d.end(), [](const DashPiece& p) { return p.dash == 4; }) == 2);

    const PathPoint same[2] = {{5, 5}, {5, 5}};
    CHECK(dash_polyline(pts, 1, 6.0f, 4.0f).empty());
    CHECK(dash_polyline(same, 2, 6.0f, 4.0f).empty());
    CHECK(dash_polyline(pts, 2, 0.0f, 4.0f).empty());
    CHECK(dash_polyline(nullptr, 2, 6.0f, 4.0f).empty());
}

TEST_CASE("path_project finds the nearest point's distance along the path",
          "[filament-path][geometry]") {
    // Down 100, a clockwise quarter arc of radius 20 turning toward -x, then left 50.
    FilamentPath p;
    p.add_line(100.0f, 0.0f, 100.0f, 100.0f);
    p.add_arc(80.0f, 100.0f, 20.0f, 0.0f, PI / 2.0f);
    p.add_line(80.0f, 120.0f, 30.0f, 120.0f);
    const float arc = 20.0f * PI / 2.0f;
    float d = -1.0f;

    SECTION("beside the first line") {
        CHECK(path_project(p, {103.0f, 40.0f}, &d) == Catch::Approx(40.0f).margin(0.01f));
        CHECK(d == Catch::Approx(3.0f).margin(0.01f));
    }
    SECTION("on the arc, half way round") {
        const PathPoint mid{80.0f + 20.0f * std::cos(PI / 4.0f),
                            100.0f + 20.0f * std::sin(PI / 4.0f)};
        CHECK(path_project(p, mid, &d) == Catch::Approx(100.0f + arc / 2.0f).margin(0.01f));
        CHECK(d == Catch::Approx(0.0f).margin(0.01f));
    }
    SECTION("beside the last line") {
        CHECK(path_project(p, {50.0f, 118.0f}, &d) ==
              Catch::Approx(100.0f + arc + 30.0f).margin(0.01f));
        CHECK(d == Catch::Approx(2.0f).margin(0.01f));
    }
    SECTION("past the end clamps to it") {
        CHECK(path_project(p, {10.0f, 120.0f}, &d) ==
              Catch::Approx(100.0f + arc + 50.0f).margin(0.01f));
        CHECK(d == Catch::Approx(20.0f).margin(0.01f));
    }
    SECTION("an empty path") {
        CHECK(path_project(FilamentPath{}, {1.0f, 1.0f}, &d) == 0.0f);
    }
}

// What the path's sensors add to a lane's drawing: a disabled sensor's band fades, the band of
// one that contradicts the tracked position turns amber with a "!" tap target beside it, and a
// homing move's target band pulses.

using namespace helix::ui::fpath;
using helix::PathSegment;

namespace {

uint8_t bit(PathSegment s) {
    return static_cast<uint8_t>(1u << static_cast<unsigned>(s));
}

/// The HUB detail frame of test_filament_path_plan.cpp: slots at x = 50..350, center 200,
/// toolhead sensor at y = 272; lane 1 loaded to the nozzle.
std::unique_ptr<FilamentPathData> loaded_hub() {
    auto d = std::make_unique<FilamentPathData>();
    d->topology = static_cast<int>(helix::PathTopology::HUB);
    d->slot_count = 4;
    d->theme.line_width_active = 3;
    d->theme.tube_gauge = 5;
    d->theme.sensor_radius = 4;
    d->theme.hub_width = 60;
    d->theme.extruder_scale = 10;
    for (int i = 0; i < 4; i++) {
        d->slot_has_prep_sensor[i] = true;
        d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::LaneExit;
    }
    d->has_hub_sensor = true;
    d->has_toolhead_sensor = true;
    d->active_slot = 1;
    d->filament_segment = static_cast<int>(PathSegment::NOZZLE);
    d->filament_color = 0x1E88E5;
    return d;
}

PathPlan& plan_for(const FilamentPathData& d) {
    static PathPlan plan;
    BaseGeometry g;
    g.width = 400;
    g.height = 400;
    g.slot_count = 4;
    for (int i = 0; i < 4; i++)
        g.slot_x[i] = 50 + 100 * i;
    g.center_x = 200;
    plan_linear_hub(compute_linear_hub_frame(d, g, 327), d, g, plan);
    return plan;
}

int count_state(const PathPlan& plan, BandState s) {
    int n = 0;
    for (int i = 0; i < plan.band_count; i++)
        n += plan.bands[i].state == s;
    return n;
}

const SensorBand* only_band(const PathPlan& plan, BandState s) {
    const SensorBand* found = nullptr;
    for (int i = 0; i < plan.band_count; i++) {
        if (plan.bands[i].state == s) {
            if (found)
                return nullptr;
            found = &plan.bands[i];
        }
    }
    return found;
}

} // namespace

TEST_CASE("FilamentPath sensor marks: the marked lane's bands show what its sensors say",
          "[filament-path][plan][path-sensors]") {
    auto d = loaded_hub();
    const int active_before = count_state(plan_for(*d), BandState::Active);
    REQUIRE(active_before > 0);
    REQUIRE(count_state(plan_for(*d), BandState::Conflict) == 0);

    SECTION("a conflict at the toolhead and a disabled lane exit") {
        d->sensor_marks = {1, bit(PathSegment::LANE), PathSegment::TOOLHEAD, PathSegment::NONE};
        const PathPlan& plan = plan_for(*d);
        const SensorBand* conflict = only_band(plan, BandState::Conflict);
        REQUIRE(conflict);
        CHECK(std::fabs(conflict->at.x - 200) < 0.5f);
        CHECK(std::fabs(conflict->at.y - 272) < 0.5f);
        const SensorBand* off = only_band(plan, BandState::Disabled);
        REQUIRE(off);
        CHECK(std::fabs(off->at.x - 150) < 0.5f);
        CHECK(count_state(plan, BandState::Active) == active_before - 2);
    }
    SECTION("a homing target pulses in place of its band") {
        d->sensor_marks = {1, 0, PathSegment::NONE, PathSegment::OUTPUT};
        const PathPlan& plan = plan_for(*d);
        CHECK(count_state(plan, BandState::Homing) == 1);
        CHECK(count_state(plan, BandState::Active) == active_before - 1);
    }
    SECTION("marks for another lane leave this one's bands alone") {
        d->sensor_marks = {2, bit(PathSegment::LANE), PathSegment::TOOLHEAD, PathSegment::NONE};
        const PathPlan& plan = plan_for(*d);
        CHECK(count_state(plan, BandState::Conflict) == 0);
        CHECK(count_state(plan, BandState::Active) == active_before);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath sensor marks: the \"!\" and the pulse rings exist only while marked",
                 "[filament-path][path-sensors]") {
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, 400, 400);
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_slot_width(w, 100);
    ui_filament_path_canvas_set_slot_overlap(w, 0);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_toolhead_sensor(w, true, true);
    ui_filament_path_canvas_set_active_slot(w, 1);
    ui_filament_path_canvas_set_filament_segment(w, static_cast<int>(PathSegment::NOZZLE));

    const auto render = [&]() {
        lv_obj_invalidate(w);
        lv_obj_update_layout(test_screen());
        process_lvgl(120);
    };
    helix::PathSensorMarks conflict;
    conflict.conflict = PathSegment::TOOLHEAD;
    helix::ui::filament_path_canvas_set_sensor_marks(w, 1, conflict);
    render();
    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.sensor_mark_valid);
    lv_area_t mark = d->hits.sensor_mark;
    CHECK(lv_area_get_width(&mark) >= 8);

    CHECK(d->hits.pulse_mark_count == 0);

    // A homing move's target is ringed by the pulse, which runs only while one is marked.
    helix::PathSensorMarks homing;
    homing.homing = PathSegment::TOOLHEAD;
    helix::ui::filament_path_canvas_set_sensor_marks(w, 1, homing);
    render();
    REQUIRE(get_data(w)->hits.pulse_mark_count == 1);
    CHECK_FALSE(get_data(w)->hits.pulse_marks[0].error);
    CHECK_FALSE(get_data(w)->hits.sensor_mark_valid);
    CHECK(get_data(w)->anim.error_pulse_active);

    helix::ui::filament_path_canvas_set_sensor_marks(w, 1, {});
    render();
    CHECK_FALSE(get_data(w)->hits.sensor_mark_valid);
    CHECK(get_data(w)->hits.pulse_mark_count == 0);
    CHECK_FALSE(get_data(w)->anim.error_pulse_active);

    // An error's band is ringed in the error color by the same pulse.
    ui_filament_path_canvas_set_error_segment(w, static_cast<int>(PathSegment::TOOLHEAD));
    render();
    REQUIRE(get_data(w)->hits.pulse_mark_count == 1);
    CHECK(get_data(w)->hits.pulse_marks[0].error);
    CHECK(get_data(w)->anim.error_pulse_active);

    ui_filament_path_canvas_set_error_segment(w, 0);
    render();
    CHECK(get_data(w)->hits.pulse_mark_count == 0);
    CHECK_FALSE(get_data(w)->anim.error_pulse_active);
}
