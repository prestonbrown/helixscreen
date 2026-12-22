// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The filament path canvas's route plan, on a fixed 400x400 frame: slots at x = 50, 150, 250,
// 350, center 200; entry -48, prep 40, hub 120 (h 40, top 100), output 140, merge 232, toolhead
// 272, nozzle 348, head top 311, inlet 316. The [hits] cases render the widget and pin the
// rects the click handler reads.

#include "ui_ams_detail.h"
#include "ui_ams_lane_spool.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/afc_wire.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/scoped_toolhead_style.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "filament_path_test_helpers.h"
#include "lvgl/lvgl.h"
#include "path_view_scale.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"
#include "theme_manager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::fpath;
using namespace fpath_test;

namespace {

constexpr int32_t W = 400;
constexpr int32_t H = 400;

// A 400x400 canvas with four slots at x = 50, 150, 250, 350 (computed slot
// positions: no slot grid, 100 px slots, no overlap).
lv_obj_t* make_canvas(lv_obj_t* screen, int topology) {
    lv_obj_t* w = ui_filament_path_canvas_create(screen);
    lv_obj_set_size(w, W, H);
    ui_filament_path_canvas_set_slot_count(w, 4);
    ui_filament_path_canvas_set_slot_width(w, 100);
    ui_filament_path_canvas_set_slot_overlap(w, 0);
    ui_filament_path_canvas_set_topology(w, topology);
    return w;
}

void render(LVGLTestFixture& fx, lv_obj_t* w) {
    lv_obj_update_layout(fx.test_screen());
    fx.process_lvgl(120);
    REQUIRE(get_data(w)->layers.render_count > 0);
}

// The frame the widget renders from: where its hub box is fitted.
LinearHubFrame widget_frame(lv_obj_t* w) {
    const FilamentPathData* d = get_data(w);
    const BaseGeometry g = compute_base_geometry(w, d);
    return compute_linear_hub_frame(*d, g);
}

bool area_eq(const lv_area_t& a, const lv_area_t& b) {
    return a.x1 == b.x1 && a.y1 == b.y1 && a.x2 == b.x2 && a.y2 == b.y2;
}

} // namespace

// Pure plan

namespace {

namespace pg = helix::ui::pathgeo;

constexpr uint32_t kSlotColors[4] = {0xE53935, 0x1E88E5, 0x43A047, 0xFDD835};
constexpr uint32_t kBypassColor = 0x8E24AA;
const lv_color_t kBg = lv_color_hex(0x101010);
// The default head's art top for nozzle 348 at extruder scale 10: 74 px tall, centered.
constexpr int32_t kGlyphTop = 311;
// Searched down from: a HUB canvas too short for the room under a hub on its lanes' bus.
constexpr int32_t kShortBusCanvas = 120;
// A canvas short enough that the hub's ratio place stands over its lanes' bus.
constexpr int32_t kShortRatioCanvas = 90;
// Its filament inlet, where the tube ends: the art's entry, 5 px under its top.
constexpr int32_t kInletY = 316;

std::unique_ptr<FilamentPathData> make_data(helix::PathTopology topo) {
    auto d = std::make_unique<FilamentPathData>();
    d->topology = static_cast<int>(topo);
    d->slot_count = 4;
    d->theme.line_width_active = 3;
    d->theme.tube_gauge = 5;
    d->theme.sensor_radius = 4;
    d->theme.hub_width = 60;
    d->theme.extruder_scale = 10;
    d->theme.color_idle = lv_color_hex(0x606060);
    d->theme.color_error = lv_color_hex(0xFF0000);
    d->theme.color_bg = kBg;
    d->theme.color_accent = lv_color_hex(0x2196F3);
    // PARALLEL lanes start as a tool changer's: no sensor before the toolhead.
    for (int i = 0; i < 4 && topo != helix::PathTopology::PARALLEL; i++) {
        d->slot_has_prep_sensor[i] = true;
        d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::LaneExit;
    }
    d->has_hub_sensor = true;
    d->show_bypass = true;
    d->has_toolhead_sensor = true;
    d->bypass_color = kBypassColor;
    return d;
}

/// A U1-shaped PARALLEL unit: an entry sensor (the feeder port) and a
/// toolhead switch on every lane, no load sensor.
std::unique_ptr<FilamentPathData> make_u1_data() {
    auto d = make_data(helix::PathTopology::PARALLEL);
    for (int i = 0; i < 4; i++)
        d->slot_has_prep_sensor[i] = true;
    d->has_toolhead_sensor = true;
    return d;
}

void load_active(FilamentPathData& d, int slot, helix::PathSegment seg) {
    d.active_slot = slot;
    d.filament_segment = static_cast<int>(seg);
    d.filament_color = kSlotColors[slot];
}

BaseGeometry geometry() {
    BaseGeometry g;
    g.width = 400;
    g.height = 400;
    g.slot_count = 4;
    for (int i = 0; i < 4; i++)
        g.slot_x[i] = 50 + 100 * i;
    g.center_x = 200;
    return g;
}

// Where a HUB lane's load sensor band sits: midway down its drop from its band to the bus.
float load_band_y(const FilamentPathData& d, int slot) {
    const pg::MergeLaneOut& lane = compute_linear_hub_frame(d, geometry(), kGlyphTop).hub_bus[slot];
    return (lane.pts[0].y + lane.pts[1].y) / 2;
}

float hub_entry_x(const FilamentPathData& d, int slot) {
    return compute_linear_hub_frame(d, geometry(), kGlyphTop).hub_bus[slot].pts[3].x;
}

PathPlan& plan_for(const FilamentPathData& d) {
    static PathPlan plan;
    const BaseGeometry g = geometry();
    plan_linear_hub(compute_linear_hub_frame(d, g, kGlyphTop), d, g, plan);
    return plan;
}

// A segment of the route ends exactly at (x, y).
bool has_boundary(const pg::FilamentPath& p, float x, float y) {
    for (int i = 0; i < p.count - 1; i++)
        if (near(seg_end(p.segs[i]), x, y))
            return true;
    return false;
}

// The hub canvas's output sensor: inside the box, its bottom row on the box's bottom edge (140).
constexpr float kHubOutputBandY = 140.0f - (kHubSensorThickness - 1) / 2.0f;

const SensorBand* band_at(const PathPlan& plan, float x, float y) {
    for (int i = 0; i < plan.band_count; i++)
        if (near(plan.bands[i].at, x, y, 0.5f))
            return &plan.bands[i];
    return nullptr;
}

// The round toolhead-sensor dot on the head at column @p x.
const SensorBand* head_dot_at(const PathPlan& plan, float x) {
    for (int i = 0; i < plan.band_count; i++)
        if (plan.bands[i].dot && std::fabs(plan.bands[i].at.x - x) < 0.5f)
            return &plan.bands[i];
    return nullptr;
}

SpanStyle style_a() {
    return {TubeWall::Active, lv_color_hex(0x112233), true, true};
}
SpanStyle style_b() {
    return {TubeWall::Plain, kBg, false, true};
}

Route route_of(std::initializer_list<SpanStyle> styles) {
    Route r;
    float y = 0;
    for (SpanStyle s : styles) {
        pg::FilamentPath piece;
        piece.add_line(0, y, 0, y + 10);
        route_append(r, piece, s);
        y += 10;
    }
    return r;
}

using helix::PathSegment;

} // namespace

TEST_CASE("FilamentPath plan: coalesce joins equal painted runs", "[filament-path][plan]") {
    Stroke out[16];
    SpanStyle hidden = style_a();
    hidden.painted = false;

    Route r = route_of({style_a(), style_a(), style_b(), style_a()});
    REQUIRE(coalesce(r, out, 16) == 3);
    CHECK((out[0].first == 0 && out[0].end == 2 && out[0].style == style_a()));
    CHECK((out[1].first == 2 && out[1].end == 3 && out[1].style == style_b()));
    CHECK((out[2].first == 3 && out[2].end == 4 && out[2].style == style_a()));

    r = route_of({style_a(), hidden, style_a()});
    REQUIRE(coalesce(r, out, 16) == 2);
    CHECK((out[0].first == 0 && out[0].end == 1));
    CHECK((out[1].first == 2 && out[1].end == 3));

    r = route_of({style_a(), style_a(), style_a(), style_a(), style_a(), style_a(), style_a()});
    REQUIRE(coalesce(r, out, 16) == 1);
    CHECK((out[0].first == 0 && out[0].end == 7));

    CHECK(coalesce(Route{}, out, 16) == 0);
}

TEST_CASE("FilamentPath plan: span_style", "[filament-path][plan]") {
    const lv_color_t fil = lv_color_hex(kSlotColors[1]);
    auto ss = [&](PathSegment span, PathSegment reached, bool on, PathSegment err) {
        return span_style(span, reached, on, err, fil, kBg);
    };

    SpanStyle s = ss(PathSegment::LANE, PathSegment::HUB, true, PathSegment::NONE);
    CHECK(s.wall == TubeWall::Active);
    CHECK(s.filled);
    CHECK(lv_color_eq(s.bore, fil));

    s = ss(PathSegment::OUTPUT, PathSegment::HUB, true, PathSegment::NONE);
    CHECK(s.wall == TubeWall::Plain);
    CHECK_FALSE(s.filled);
    CHECK(lv_color_eq(s.bore, kBg));

    s = ss(PathSegment::LANE, PathSegment::LANE, false, PathSegment::NONE);
    CHECK(s.wall == TubeWall::Plain);
    CHECK(s.filled);

    s = ss(PathSegment::OUTPUT, PathSegment::NOZZLE, true, PathSegment::OUTPUT);
    CHECK(s.wall == TubeWall::Error);
    CHECK(s.filled);

    s = ss(PathSegment::OUTPUT, PathSegment::HUB, true, PathSegment::OUTPUT);
    CHECK(s.wall == TubeWall::Error);
    CHECK_FALSE(s.filled);

    // The error marks whichever lane it is given; lane_error() decides which.
    s = ss(PathSegment::OUTPUT, PathSegment::NOZZLE, false, PathSegment::OUTPUT);
    CHECK(s.wall == TubeWall::Error);
    CHECK(s.filled);
}

TEST_CASE("FilamentPath plan: band_state", "[filament-path][plan]") {
    CHECK(band_state(PathSegment::HUB, PathSegment::LANE, true, PathSegment::NONE) ==
          BandState::Empty);
    CHECK(band_state(PathSegment::HUB, PathSegment::HUB, true, PathSegment::NONE) ==
          BandState::Active);
    CHECK(band_state(PathSegment::PREP, PathSegment::LANE, false, PathSegment::NONE) ==
          BandState::Loaded);
    CHECK(band_state(PathSegment::PREP, PathSegment::NONE, false, PathSegment::NONE) ==
          BandState::Empty);
    CHECK(band_state(PathSegment::TOOLHEAD, PathSegment::HUB, true, PathSegment::TOOLHEAD) ==
          BandState::Error);
}

TEST_CASE("FilamentPath plan: one lane into a hub is no hub: its tube runs on drawn",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->slot_count = 1;
    REQUIRE(hub_is_bare(*d));
    load_active(*d, 0, PathSegment::NOZZLE);
    const PathPlan& plan = plan_for(*d);
    REQUIRE(plan.active_route >= 0);
    // One stroke from spool to inlet: nothing hidden where a hub box would stand.
    Stroke strokes[16];
    CHECK(coalesce(plan.routes[plan.active_route], strokes, 16) == 1);
    // Two lanes do gather in a hub.
    d->slot_count = 2;
    CHECK_FALSE(hub_is_bare(*d));
}

TEST_CASE("FilamentPath plan: HUB active route runs unbroken from spool to inlet",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    const PathPlan& plan = plan_for(*d);

    REQUIRE(plan.active_route >= 0);
    const Route& r = plan.routes[plan.active_route];
    REQUIRE(r.path.count > 0);
    CHECK(near(seg_start(r.path.segs[0]), 150, -48));
    CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, kInletY));
    CHECK(contiguous(r.path));
    CHECK(has_boundary(r.path, 150, 40));
    CHECK(has_boundary(r.path, 200, 140));
    CHECK(has_boundary(r.path, 200, 232));
    CHECK(has_boundary(r.path, 200, 272));

    // The unpainted hub interior splits it into one stroke above and one below: the first ends
    // where the lane meets the hub's face on the bus.
    Stroke strokes[16];
    REQUIRE(coalesce(r, strokes, 16) == 2);
    for (int i = 0; i < 2; i++) {
        CHECK(strokes[i].style.wall == TubeWall::Active);
        CHECK(strokes[i].style.filled);
    }
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    CHECK(near(seg_end(r.path.segs[strokes[0].end - 1]), f.hub_bus[1].pts[2].x,
               f.hub_bus[1].pts[2].y));
    CHECK(near(seg_start(r.path.segs[strokes[1].first]), 200, 140));

    REQUIRE(plan.band_count == 11);
    const SensorBand* active[] = {band_at(plan, 150, 40), band_at(plan, 150, load_band_y(*d, 1)),
                                  band_at(plan, 200, kHubOutputBandY), band_at(plan, 200, 232),
                                  band_at(plan, 200, 272)};
    for (const SensorBand* b : active) {
        REQUIRE(b != nullptr);
        CHECK(b->state == BandState::Active);
    }
    int empty = 0;
    for (int i = 0; i < plan.band_count; i++)
        empty += plan.bands[i].state == BandState::Empty;
    CHECK(empty == 6);
}

TEST_CASE("FilamentPath plan: under a drawn unit each lane shows one sensor mark",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    d->view_hub_h = 24;
    d->art_sensors = true;
    d->art_draws_prep = false;
    for (int i = 0; i < 4; i++) {
        d->slot_has_prep_sensor[i] = true;
        d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::LaneExit;
    }
    const PathPlan& plan = plan_for(*d);
    for (int i = 0; i < 4; i++) {
        int marks = 0;
        for (int b = 0; b < plan.band_count; b++)
            marks += std::fabs(plan.bands[b].at.x - (50.0f + 100 * i)) < 1.0f;
        CAPTURE(i);
        CHECK(marks == 1);
    }
}

// The merge bus: lanes drop onto one shared run into the hub's center

namespace {

// True when @p q lies on @p p, within a pixel.
bool on_path(const pg::FilamentPath& p, pg::PathPoint q) {
    float dist = 1e9f;
    if (p.count == 0)
        return false;
    pg::path_project(p, q, &dist);
    return dist < 1.0f;
}

// Halfway along a HUB lane's run on its bus, from the foot of its drop to the hub's center.
pg::PathPoint bus_run_mid(const LinearHubFrame& f, int slot) {
    const pg::MergeLaneOut& l = f.hub_bus[slot];
    return {(l.pts[1].x + l.pts[2].x) / 2, (l.pts[1].y + l.pts[2].y) / 2};
}

// The bus fixture's edge: the outlets step down 6 px a lane to the right, as on a unit drawn in
// perspective, with no load sensors, so a lane's run past its prep band reaches the hub's.
BaseGeometry slanted_bus(FilamentPathData& d) {
    for (int i = 0; i < 4; i++) {
        d.lane_entry_rise[i] = 6 * (3 - i);
        d.lane_band_drop[i] = 12;
        d.slot_load_sensor[i] = helix::ui::LoadSensorPlace::None;
    }
    BaseGeometry g = geometry();
    g.lane_entry_y = -20;
    return g;
}

} // namespace

TEST_CASE("FilamentPath plan: a lane's bus run fills once the hub sensor reads it, the trunk "
          "once the toolhead's does",
          "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    const pg::PathPoint bus = bus_run_mid(f, 0);
    // On the trunk between the hub's outlet (140) and the toolhead band (272).
    const pg::PathPoint trunk{200.0f, 206.0f};
    const auto filled_at = [&](PathSegment reached, pg::PathPoint q) {
        load_active(*d, 0, reached);
        const Route& r = plan_for(*d).routes[0];
        REQUIRE(on_path(r.path, q));
        return on_path(filled_prefix(r), q);
    };
    CHECK_FALSE(filled_at(PathSegment::LANE, bus));
    CHECK_FALSE(filled_at(PathSegment::HUB, bus));
    CHECK(filled_at(PathSegment::OUTPUT, bus));
    CHECK_FALSE(filled_at(PathSegment::OUTPUT, trunk));
    CHECK(filled_at(PathSegment::TOOLHEAD, bus));
    CHECK(filled_at(PathSegment::TOOLHEAD, trunk));
}

TEST_CASE("FilamentPath plan: a lane fault reddens the faulted lane's bus run, not the lanes "
          "sharing the bus",
          "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 3, PathSegment::LANE);
    d->error_segment = static_cast<int>(PathSegment::LANE);
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    const PathPlan& plan = plan_for(*d);
    // The style of the span of lane @p i's route at the middle of its bus run.
    const auto bus_wall = [&](int i) {
        const Route& r = plan.routes[i];
        const float at = pg::path_project(r.path, bus_run_mid(f, i));
        float walked = 0.0f;
        for (int k = 0; k < r.path.count; k++) {
            walked += pg::seg_length(r.path.segs[k]);
            if (walked >= at)
                return r.style[k].wall;
        }
        FAIL("the bus run is not on the route");
        return TubeWall::Plain;
    };
    CHECK(bus_wall(3) == TubeWall::Error);
    // Lane 2 runs along the same stretch of bus into the hub.
    REQUIRE(f.hub_bus[2].pts[1].y == f.hub_bus[3].pts[1].y);
    CHECK(bus_wall(2) == TubeWall::Plain);
}

TEST_CASE("FilamentPath plan: the bypass owns the trunk below its merge only while engaged",
          "[filament-path][plan][sensor_bound]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->active_slot = -1;

    SECTION("disengaged: nothing in it") {
        const PathPlan& plan = plan_for(*d);
        REQUIRE(plan.bypass_route >= 0);
        CHECK(filled_prefix(plan.routes[plan.bypass_route]).count == 0);
    }
    SECTION("engaged, under a buffer") {
        d->buffer_present = true;
        d->bypass_active = true;
        const PathPlan& plan = plan_for(*d);
        CHECK_FALSE(plan.buffer_has_filament);
        CHECK(plan.active_route == -1);

        REQUIRE(plan.trunk_route >= 0);
        const Route& t = plan.routes[plan.trunk_route];
        REQUIRE(t.path.count > 0);
        // Under a buffer the bypass merges in the clear room over the head: glyph top less 2r.
        CHECK(near(seg_end(t.path.segs[t.path.count - 1]), 200, kGlyphTop - 8));
        for (int i = 0; i < t.path.count; i++) {
            CHECK(t.style[i].wall == TubeWall::Plain);
            CHECK_FALSE(t.style[i].filled);
        }

        REQUIRE(plan.bypass_route >= 0);
        const Route& b = plan.routes[plan.bypass_route];
        REQUIRE(b.path.count > 0);
        CHECK(near(seg_start(b.path.segs[0]), 400 * kBypassXRatio, // the spool's bottom
                   (float)(kGlyphTop - 8) - helix::ui::bypass_spool_bottom_above_merge(), 1.0f));
        CHECK(near(seg_end(b.path.segs[b.path.count - 1]), 200, kInletY));
        CHECK(contiguous(b.path));
        CHECK(filled_prefix(b).count == b.path.count);
        for (int i = 0; i < b.path.count; i++) {
            CHECK(b.style[i].wall == TubeWall::Active);
            CHECK(lv_color_eq(b.style[i].bore, lv_color_hex(kBypassColor)));
        }
    }
    SECTION("a hub on the head: the bypass feeds the head directly") {
        d->hub_on_toolhead = true;
        const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
        // The direct feed joins the stub between the head's hub and the toolhead band.
        CHECK(f.bypass_merge_y > f.output_y);
        CHECK(f.bypass_merge_y < f.toolhead_y);
        const auto merge_y = static_cast<float>(f.bypass_merge_y);

        SECTION("engaged, it owns the stub down to the head's inlet") {
            d->bypass_active = true;
            const PathPlan& plan = plan_for(*d);
            REQUIRE(plan.bypass_route >= 0);
            const Route& b = plan.routes[plan.bypass_route];
            REQUIRE(b.path.count > 0);
            CHECK(contiguous(b.path));
            CHECK(has_boundary(b.path, 200, merge_y));
            CHECK(near(seg_end(b.path.segs[b.path.count - 1]), 200, kInletY));
            for (int i = 0; i < b.path.count; i++)
                CHECK(b.style[i].wall == TubeWall::Active);
            REQUIRE(plan.trunk_route >= 0);
            const Route& t = plan.routes[plan.trunk_route];
            REQUIRE(t.path.count > 0);
            CHECK(near(seg_end(t.path.segs[t.path.count - 1]), 200, merge_y));
        }
        SECTION("disengaged, a loaded lane runs on past the merge and the bypass stops there") {
            load_active(*d, 1, PathSegment::NOZZLE);
            const PathPlan& plan = plan_for(*d);
            REQUIRE(plan.bypass_route >= 0);
            const Route& b = plan.routes[plan.bypass_route];
            REQUIRE(b.path.count > 0);
            CHECK(near(seg_end(b.path.segs[b.path.count - 1]), 200, merge_y));
            REQUIRE(plan.active_route == 1);
            const Route& r = plan.routes[1];
            CHECK(has_boundary(r.path, 200, merge_y));
            CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, kInletY));
        }
    }
}

TEST_CASE("FilamentPath plan: the longest route and sixteen lanes fit the segment budgets",
          "[filament-path][plan]") {
    static PathPlan plan;
    const auto plan_fits = [&](const FilamentPathData& d, const BaseGeometry& g) {
        plan_linear_hub(compute_linear_hub_frame(d, g, kGlyphTop), d, g, plan);
        CHECK(plan.dropped == 0);
        for (int i = 0; i < plan.route_count; i++)
            CHECK(plan.routes[i].dropped == 0);
        REQUIRE(plan.active_route >= 0);
        CHECK(contiguous(plan.routes[plan.active_route].path));
    };
    {
        auto d = make_data(helix::PathTopology::HUB);
        d->hub_on_toolhead = true;
        d->show_bypass = false;
        load_active(*d, 0, PathSegment::NOZZLE);
        plan_fits(*d, geometry());
        const Route& r = plan.routes[0];
        CHECK(near(seg_start(r.path.segs[0]), 50, -48));
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, kInletY));
    }
    auto d = make_data(helix::PathTopology::HUB);
    d->slot_count = 16;
    BaseGeometry g;
    g.width = 800;
    g.height = 400;
    g.slot_count = 16;
    for (int i = 0; i < 16; i++) {
        d->slot_has_prep_sensor[i] = true;
        d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::LaneExit;
        g.slot_x[i] = 25 + 50 * i;
    }
    g.center_x = 400;
    d->buffer_present = true;
    load_active(*d, 1, PathSegment::NOZZLE);
    plan_fits(*d, g);
    // 16 prep + 16 load + output, merge, toolhead.
    CHECK(plan.band_count == 35);
}

TEST_CASE("FilamentPath plan: route_append reports what it drops", "[filament-path][plan]") {
    Route r;
    pg::FilamentPath piece;
    for (int i = 0; i < 10; i++)
        piece.add_line(0, (float)i, 0, (float)i + 1);
    CHECK(route_append(r, piece, style_a()));
    CHECK_FALSE(route_append(r, piece, style_a()));
    CHECK(r.path.count == pg::FilamentPath::kMaxSegs);
    CHECK(r.dropped == 20 - pg::FilamentPath::kMaxSegs);
}

TEST_CASE("FilamentPath plan: sensor bands only where the unit reports the sensor",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);

    SECTION("no load sensors: no band between prep and hub") {
        for (int i = 0; i < 4; i++)
            d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::None;
        const PathPlan& plan = plan_for(*d);
        for (int i = 0; i < 4; i++)
            CHECK(band_at(plan, 50.0f + 100 * i, load_band_y(*d, i)) == nullptr);
        CHECK(contiguous(plan.routes[1].path));
    }
    SECTION("no hub sensor: no band on the hub outlet") {
        d->has_hub_sensor = false;
        const PathPlan& plan = plan_for(*d);
        CHECK(band_at(plan, 200, kHubOutputBandY) == nullptr);
        CHECK(band_at(plan, 200, 272) != nullptr); // the toolhead sensor stays
    }
    SECTION("the load band reads LANE") {
        load_active(*d, 1, PathSegment::LANE);
        CHECK(band_at(plan_for(*d), 150, load_band_y(*d, 1))->state == BandState::Active);
        load_active(*d, 1, PathSegment::PREP);
        CHECK(band_at(plan_for(*d), 150, load_band_y(*d, 1))->state == BandState::Empty);
    }
}

TEST_CASE("FilamentPath plan: the strand past the hub is painted over the lanes sharing its bus",
          "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 2, PathSegment::NOZZLE);
    REQUIRE(plan_for(*d).top_route == 2);
    // Unloaded, in the same plan: no strand reaches the hub, so no lane stays over the bus.
    d->filament_segment = static_cast<int>(PathSegment::NONE);
    d->active_slot = -1;
    CHECK(plan_for(*d).top_route == -1);
    // Lane 1 is selected and empty; lane 0's strand reached past the hub.
    d->active_slot = 1;
    d->slot_filament_states[0] = {PathSegment::OUTPUT, kSlotColors[0]};
    CHECK(plan_for(*d).top_route == 0);
}

TEST_CASE("FilamentPath plan: filament stuck in the hub with no lane fills the idle trunk",
          "[filament-path][plan][stuck]") {
    auto d = make_data(helix::PathTopology::HUB);
    REQUIRE(d->active_slot < 0);

    SECTION("the hub sensor reads filament: its band shows it, the trunk below stays empty") {
        d->hub_sensor_triggered = true;
        const PathPlan& plan = plan_for(*d);
        REQUIRE(plan.trunk_route >= 0);
        const Route& t = plan.routes[plan.trunk_route];
        CHECK(filled_prefix(t).count == 0);
        CHECK(t.style[0].wall == TubeWall::Plain);
        const SensorBand* out = band_at(plan, 200, kHubOutputBandY);
        REQUIRE(out != nullptr);
        CHECK(out->state == BandState::Loaded);
        CHECK(band_at(plan, 200, 272)->state == BandState::Empty);
    }
    SECTION("an error at the hub: its sensor band shows the fault, nothing below it") {
        d->hub_sensor_triggered = true;
        d->error_segment = static_cast<int>(PathSegment::HUB);
        const PathPlan& plan = plan_for(*d);
        REQUIRE(plan.trunk_route >= 0);
        const SensorBand* out = band_at(plan, 200, kHubOutputBandY);
        REQUIRE(out != nullptr);
        CHECK(out->state == BandState::Error);
        const Route& t = plan.routes[plan.trunk_route];
        CHECK(filled_prefix(t).count == 0);
        bool error_wall = false;
        for (int i = 0; i < t.path.count; i++)
            error_wall |= t.style[i].wall == TubeWall::Error;
        CHECK_FALSE(error_wall);
    }
    SECTION("nothing read: an empty trunk") {
        const PathPlan& plan = plan_for(*d);
        CHECK_FALSE(plan.routes[plan.trunk_route].style[0].filled);
        CHECK(band_at(plan, 200, kHubOutputBandY)->state == BandState::Empty);
    }
}

TEST_CASE("FilamentPath: a system error shows on the unit that owns it",
          "[filament-path][plan][lane_error][hub_strand]") {
    helix::AmsSystemInfo info;
    info.units.resize(2);
    for (int u = 0; u < 2; u++) {
        info.units[u].slot_count = 4;
        info.units[u].first_slot_global_index = 4 * u;
        info.units[u].has_hub_sensor = true;
        info.units[u].slots.resize(4);
        for (int i = 0; i < 4; i++)
            info.units[u].slots[i].global_index = 4 * u + i;
    }
    const auto shows = [&](int unit, PathSegment at = PathSegment::NONE) {
        return helix::ui::ams_detail_error_in_view(info, unit, at);
    };
    info.current_slot = 5;
    CHECK((shows(1) && !shows(0) && shows(-1)));

    info.current_slot = -1;
    CHECK_FALSE(shows(0));
    info.units[1].hub_sensor_triggered = true; // unit 1's hub holds the strand
    CHECK((shows(1, PathSegment::HUB) && !shows(0, PathSegment::HUB)));
    CHECK((shows(0, PathSegment::TOOLHEAD) && shows(1, PathSegment::TOOLHEAD)));
    info.units[0].slots[2].error = helix::SlotError{"jam", helix::SlotError::ERROR};
    CHECK((shows(0) && !shows(1)));
}

TEST_CASE("FilamentPath: the operation's tip eases toward the next sensor and never reaches it",
          "[filament-path][plan][tip]") {
    SECTION("simulated: most of the run in the expected time, then a creep short of it") {
        float last = 0.0f;
        helix::test::SampleChecks samples;
        for (uint32_t ms : {0u, 500u, 2000u, 4000u, 60000u, 3600000u}) {
            const float p = tip_progress(ms, 4000, -1);
            SAMPLE_CHECK(samples, (p >= last && p < 1.0f), ms);
            last = p;
        }
        samples.done(6);
        CHECK(tip_progress(4000, 4000, -1) == Catch::Approx(0.9f * kTipMaxFraction));
        CHECK(tip_progress(3600000, 4000, -1) <= kTipMaxFraction);
    }
    SECTION("measured: follows the backend's position, still short of the sensor") {
        CHECK(tip_progress(0, 4000, 40) == Catch::Approx(0.40f));
        CHECK(tip_progress(60000, 4000, 40) == Catch::Approx(0.40f));
        CHECK(tip_progress(0, 4000, 100) == Catch::Approx(kTipMaxFraction));
    }
}

TEST_CASE("FilamentPath: the operation's tip runs between the sensors that bound it",
          "[filament-path][plan][tip]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::OUTPUT); // the hub sensor reads, the toolhead's does not
    const PathPlan& plan = plan_for(*d);
    const TipRun run = tip_run(plan.routes[plan.active_route], plan, 272.0f);
    REQUIRE(run.valid);
    REQUIRE(run.prev < run.fill_end);
    REQUIRE(run.fill_end < run.next);
    CHECK(run.next_is_head); // the bowden, up to the toolhead band
    CHECK(pg::path_point_at(run.path, run.next).y == Catch::Approx(272).margin(1.5));

    d->path_cache.tip_valid = true;
    d->path_cache.tip_path = run.path;
    d->path_cache.tip_fill_end = run.fill_end;
    d->path_cache.tip_prev = run.prev;
    d->path_cache.tip_next = run.next;
    d->path_cache.tip_next_is_head = run.next_is_head;
    d->anim.flow_active = true;

    SECTION("a load: forward from the fill, short of the next sensor") {
        d->anim.operation = AnimDirection::LOADING;
        const auto early = operation_tip(*d, 100);
        const auto late = operation_tip(*d, 600000);
        REQUIRE(early);
        REQUIRE(late);
        CHECK(early->tip > run.fill_end);
        CHECK(late->tip > early->tip);
        CHECK(late->tip < run.next);
    }
    SECTION("a load with a measured bowden position: the tip stands there") {
        d->anim.operation = AnimDirection::LOADING;
        d->bowden_fill = 50;
        const auto t = operation_tip(*d, 0);
        REQUIRE(t);
        CHECK(t->tip == Catch::Approx(run.fill_end + 0.5f * (run.next - run.fill_end)));
    }
    SECTION("an unload or eject: back from the sensor that cleared toward the one still reading") {
        // The toolhead sensor has cleared, the hub still reads: the strand leaves the bowden.
        d->anim.operation = AnimDirection::UNLOADING;
        const auto early = operation_tip(*d, 100);
        const auto late = operation_tip(*d, 600000);
        REQUIRE(early);
        REQUIRE(late);
        CHECK(early->tip < run.next);
        CHECK(late->tip < early->tip);
        CHECK(late->tip > run.fill_end);
    }
    SECTION("an unload with a measured bowden position: the tip stands there") {
        d->anim.operation = AnimDirection::UNLOADING;
        d->bowden_fill = 30; // 30% of the bowden still filled from the hub
        const auto t = operation_tip(*d, 0);
        REQUIRE(t);
        CHECK(t->tip == Catch::Approx(run.fill_end + 0.3f * (run.next - run.fill_end)));
    }
    SECTION("the operation over or failed: no tip") {
        d->anim.operation = AnimDirection::NONE;
        CHECK_FALSE(operation_tip(*d, 100).has_value());
    }
}

TEST_CASE("FilamentPath plan: a buffer fault tints the buffer box, not the hub",
          "[filament-path][plan][hub_tint]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->theme.color_hub_bg = lv_color_hex(0x303030);
    d->theme.color_hub_border = lv_color_hex(0x707070);
    d->theme.color_buffer[2] = lv_color_hex(0xD03030);
    d->buffer_present = true;
    d->buffer_fault_state = 2;
    load_active(*d, 1, PathSegment::NOZZLE);
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);

    const BoxColors hub = resolve_hub_tint(*d, f, true);
    CHECK(lv_color_eq(hub.border, d->theme.color_hub_border));
    CHECK(lv_color_eq(hub.bg, ph_blend(f.hub_bg, lv_color_hex(kSlotColors[1]), 0.33f)));
    const BoxColors buffer = buffer_box_colors(*d, true, lv_color_hex(kSlotColors[1]));
    CHECK(lv_color_eq(buffer.border, d->theme.color_buffer[2]));

    // An error at the hub is the hub's.
    d->error_segment = static_cast<int>(PathSegment::HUB);
    const LinearHubFrame fe = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    CHECK(lv_color_eq(resolve_hub_tint(*d, fe, true).border, fe.error_color));
}

// PARALLEL and MIXED
// Same 400x400 frame, default glyph at tool scale 6 (bottom 16 below its
// center). PARALLEL: entry -48, sensor 198, toolhead 280 (glyph bottom 296),
// nozzle top 268. MIXED: sensor 78, hub 159 (h 38, top 140, bottom 178) at
// x 300 for hub lanes 2 and 3, toolhead 304 (glyph bottom 320), nozzle top 292.

namespace {

PathPlan& parallel_plan(const FilamentPathData& d, const BaseGeometry& g = geometry()) {
    static PathPlan plan;
    plan_parallel(d, g, plan);
    return plan;
}

PathPlan& mixed_plan(const FilamentPathData& d) {
    static PathPlan plan;
    const BaseGeometry g = geometry();
    plan_mixed(compute_mixed_frame(d, g), d, g, plan);
    return plan;
}

// Where a MIXED tube meets its head: its filament inlet.
float mixed_inlet_y(const FilamentPathData& d) {
    const MixedFrame m = compute_mixed_frame(d, geometry());
    return (float)path_toolhead_inlet(m.toolhead_y, m.tool_scale).y;
}

} // namespace

TEST_CASE("FilamentPath plan: a PARALLEL entry sensor clamps the tube below its spool",
          "[filament-path][plan][parallel][lane_entry]") {
    auto d = make_u1_data();
    d->slot_has_prep_sensor[3] = false;
    load_active(*d, 0, PathSegment::NOZZLE);                          // mounted, reading
    d->slot_filament_states[1] = {PathSegment::PREP, kSlotColors[1]}; // at the feeder only
    d->slot_filament_states[3] = {PathSegment::PREP, kSlotColors[3]}; // no sensor published
    BaseGeometry g = geometry();
    g.lane_entry_y = -20;
    static PathPlan plan;
    plan_parallel(*d, g, plan);
    const ParallelRows rows = parallel_rows(*d, g);
    // Three tube gauges below the cap, well above the toolhead sensor.
    CHECK(rows.prep_y == rows.entry_y + 3 * d->theme.tube_gauge);
    REQUIRE(rows.prep_y < rows.sensor_y - 2 * d->theme.tube_gauge);

    const SensorBand* mounted = band_at(plan, 50, (float)rows.prep_y);
    REQUIRE(mounted != nullptr);
    CHECK(mounted->state == BandState::Active);
    const SensorBand* feeder = band_at(plan, 150, (float)rows.prep_y);
    REQUIRE(feeder != nullptr);
    CHECK(feeder->state == BandState::Loaded);
    CHECK(lv_color_eq(feeder->fill, lv_color_hex(kSlotColors[1])));
    const SensorBand* clear = band_at(plan, 250, (float)rows.prep_y);
    REQUIRE(clear != nullptr);
    CHECK(clear->state == BandState::Empty);
    CHECK(band_at(plan, 350, (float)rows.prep_y) == nullptr);

    // Filament only the entry sensor sees fills the tube down to that band.
    const Route& r1 = plan.routes[1];
    REQUIRE(r1.path.count == 3);
    CHECK(near(seg_end(r1.path.segs[0]), 150, (float)rows.prep_y));
    CHECK(r1.style[0].filled);
    CHECK_FALSE(r1.style[1].filled);
    CHECK_FALSE(r1.style[2].filled);
    const SensorBand* toolhead = head_dot_at(plan, 150);
    REQUIRE(toolhead != nullptr);
    CHECK(toolhead->state == BandState::Empty);
    // The mounted lane is filled all the way down.
    for (int k = 0; k < plan.routes[0].path.count; k++)
        CHECK(plan.routes[0].style[k].filled);
    // A lane without the sensor keeps one span down to its toolhead sensor, empty until that
    // sensor reads.
    const Route& r3 = plan.routes[3];
    REQUIRE(r3.path.count == 2);
    CHECK_FALSE(r3.style[0].filled);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "FilamentPath: a PARALLEL lane's entry reading becomes LANE only with a load sensor",
    "[filament-path][plan][parallel]") {
    // AFC's PARALLEL units have prep and load sensors on every lane.
    for (const bool load_sensor : {false, true}) {
        CAPTURE(load_sensor);
        lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::PARALLEL));
        ui_filament_path_canvas_set_slot_prep_sensor(w, 1, true);
        if (load_sensor)
            ui_filament_path_canvas_set_slot_load_sensor(w, 1,
                                                         helix::ui::LoadSensorPlace::LaneExit);
        ui_filament_path_canvas_set_active_slot(w, 1);
        ui_filament_path_canvas_set_filament_segment(w, static_cast<int>(PathSegment::PREP));
        CHECK(get_data(w)->filament_segment ==
              static_cast<int>(load_sensor ? PathSegment::LANE : PathSegment::PREP));
        lv_obj_delete(w);
    }
}

TEST_CASE("FilamentPath plan: PARALLEL heads spread wider than lanes too close for them",
          "[filament-path][plan][parallel]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    BaseGeometry g = geometry();
    const ParallelRows rows = parallel_rows(*d, g);
    const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, 0, rows.tool_scale);
    const int32_t head_w = b.right - b.left;
    SECTION("lanes a head apart: each head under its lane") {
        for (int i = 0; i < 4; ++i)
            CHECK(parallel_head_x(*d, g, rows, i) == g.slot_x[i]);
    }
    SECTION("lanes closer than a head: heads a head's width apart, inside the canvas") {
        for (int i = 0; i < 4; ++i)
            g.slot_x[i] = 180 + 12 * i;
        for (int i = 1; i < 4; ++i)
            CHECK(parallel_head_x(*d, g, rows, i) - parallel_head_x(*d, g, rows, i - 1) > head_w);
        CHECK(parallel_head_x(*d, g, rows, 0) - head_w / 2 >= g.x_off);
        CHECK(parallel_head_x(*d, g, rows, 3) + head_w / 2 <= g.x_off + g.width);
        // Each tube ends on its own head's inlet.
        const PathPlan& plan = parallel_plan(*d, g);
        const float inlet = (float)path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).y;
        for (int i = 0; i < 4; ++i) {
            const pg::FilamentPath& p = plan.routes[i].path;
            CHECK(
                near(seg_end(p.segs[p.count - 1]), (float)parallel_head_x(*d, g, rows, i), inlet));
        }
    }
}

namespace {
/// A tool changer's lanes under a view scale as the AMS panel lays them out at 800x480: six
/// lanes 59 px apart over a canvas with height to spare under them.
struct ToolRow {
    std::unique_ptr<FilamentPathData> d = make_data(helix::PathTopology::PARALLEL);
    BaseGeometry g = geometry();
    ToolRow(int lanes, int32_t pitch, int32_t height) {
        d->view_hub_h = 24;
        d->view_unit = 9.5f;
        d->slot_count = lanes;
        d->theme.sensor_radius = 5;
        d->theme.tool_tag_w = 16;
        d->theme.tool_tag_h = 14;
        d->theme.tool_tag_inset = 2;
        g.width = 430;
        g.height = height;
        g.slot_count = lanes;
        const int32_t first = g.width / 2 - pitch * (lanes - 1) / 2;
        for (int i = 0; i < lanes; ++i)
            g.slot_x[i] = first + pitch * i;
    }
    int32_t head_w(int32_t scale) const {
        const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, 0, scale);
        return b.right - b.left;
    }
    /// One head's share of a row: its drawing and the gap to its neighbor.
    int32_t step(int32_t scale) const {
        return head_w(scale) + 4 * d->theme.sensor_radius;
    }
};
} // namespace

TEST_CASE("FilamentPath plan: a tool changer's heads grow with the room, on their own lanes",
          "[filament-path][plan][parallel][art-fit]") {
    const auto on_lanes = [](const ToolRow& t, const ParallelRows& r) {
        for (int i = 0; i < t.g.slot_count; ++i) {
            CAPTURE(i);
            CHECK(parallel_head_x(*t.d, t.g, r, i) == t.g.slot_x[i]);
        }
    };
    {
        // Wider than six heads in half the canvas, and no wider than the pitch: one more step
        // would crowd a neighbor.
        ToolRow t(6, 59, 261);
        const ParallelRows r = parallel_rows(*t.d, t.g);
        CHECK(6 * t.step(r.tool_scale) > t.g.width / 2);
        CHECK(t.step(r.tool_scale) <= 59);
        CHECK(t.step(r.tool_scale + 1) > 59);
        on_lanes(t, r);
    }
    // Lanes far apart, so only the height bounds the heads, at every height from the least up,
    // hanging from the canvas top or from a spool edge.
    for (const bool edge : {false, true}) {
        ToolRow t(4, 100, 261);
        if (edge)
            t.g.lane_entry_y = 40;
        const int32_t least = per_lane_required_height(*t.d, t.g);
        bool grew = false;
        for (int32_t h = least + 12; h <= least + 300; h += 6) {
            CAPTURE(edge, h);
            t.g.height = h;
            const ParallelRows r = parallel_rows(*t.d, t.g);
            grew |= r.tool_scale > t.d->theme.extruder_scale;
            if (edge)
                REQUIRE(r.entry_y > t.g.lane_entry_y);
            const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, r.toolhead_y, r.tool_scale);
            CHECK((float)(b.top - r.entry_y) >= 9.2f * t.d->view_unit);
            CHECK(r.sensor_y <= path_toolhead_inlet(r.toolhead_y, r.tool_scale).y);
        }
        CHECK(grew);
    }
    // Nothing but the cap of 1.6 times the view's head bounds these.
    ToolRow tall(2, 200, 900);
    CHECK(parallel_rows(*tall.d, tall.g).tool_scale == 16);
    // Outer lanes near the canvas edges: a larger head, tag included, would step in and bend
    // its tube.
    ToolRow t(3, 70, 400);
    t.g.slot_x[0] = 18;
    t.g.slot_x[1] = 88;
    t.g.slot_x[2] = 158;
    t.g.width = 190;
    on_lanes(t, parallel_rows(*t.d, t.g));
}

TEST_CASE("FilamentPath plan: an error reddens its own span and band, and nothing else",
          "[filament-path][plan][lane_error]") {
    constexpr int kActive = -1, kTrunk = -2, kBypass = -3; // routes; 0 and up is a lane
    constexpr int kAny = 100, kBus = 101;                  // spans; -1 is the last, -2 before it
    constexpr float kLoad = -1.0f;                         // the lane's load sensor row
    struct Wall {
        int route;
        int span;
        TubeWall wall;
        bool is = true;
    };
    struct Band {
        int x;
        float y;
        BandState state;
    };
    struct Row {
        const char* name;
        helix::PathTopology topo;
        int active; // -1: nothing mounted
        PathSegment reached;
        PathSegment error;
        std::vector<Wall> walls;
        std::vector<Band> bands;
    };
    using T = helix::PathTopology;
    using S = PathSegment;
    using W = TubeWall;
    using B = BandState;
    const Row rows[] = {
        {"filled to PREP",
         T::HUB,
         1,
         S::PREP,
         S::NONE,
         {{1, 0, W::Active}, {1, kBus, W::Plain}},
         {{150, kLoad, B::Empty}}},
        {"at PREP with the lane loaded",
         T::HUB,
         1,
         S::LANE,
         S::PREP,
         {{1, 0, W::Active}, {1, kBus, W::Active}, {1, kAny, W::Error, false}},
         {{150, 40, B::Error}}},
        {"at LANE", T::HUB, 1, S::LANE, S::LANE, {{1, 0, W::Active}, {1, kBus, W::Error}}, {}},
        // The TOOLHEAD run is the error; the runs either side stay filled.
        {"toolhead, AMS lane",
         T::HUB,
         1,
         S::NOZZLE,
         S::TOOLHEAD,
         {{kActive, -2, W::Error}, {kActive, -1, W::Active}},
         {}},
        {"toolhead, bypass",
         T::HUB,
         -1,
         S::NONE,
         S::TOOLHEAD,
         {{kBypass, 2, W::Active}, {kBypass, 3, W::Error}, {kBypass, 4, W::Active}},
         {{200, 272, B::Error}}},
        {"OUTPUT, idle trunk",
         T::HUB,
         -1,
         S::NONE,
         S::OUTPUT,
         {{kTrunk, 0, W::Error}},
         {{200, kHubOutputBandY, B::Error}}},
        {"PARALLEL mounted lane",
         T::PARALLEL,
         1,
         S::NOZZLE,
         S::NOZZLE,
         {{1, 0, W::Active}, {1, 1, W::Error}, {0, 1, W::Plain}},
         {}},
        {"MIXED direct lane",
         T::MIXED,
         0,
         S::NOZZLE,
         S::NOZZLE,
         {{0, 1, W::Error}, {kTrunk, 0, W::Plain}},
         {}},
        {"MIXED idle trunk", T::MIXED, -1, S::NONE, S::NOZZLE, {{kTrunk, 0, W::Error}}, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto d = make_data(row.topo);
        d->slot_is_hub_routed[2] = d->slot_is_hub_routed[3] = row.topo == T::MIXED;
        d->bypass_active = row.walls[0].route == kBypass;
        d->active_slot = row.active;
        if (row.active >= 0)
            load_active(*d, row.active, row.reached);
        d->error_segment = static_cast<int>(row.error);
        const PathPlan& plan = row.topo == T::PARALLEL ? parallel_plan(*d)
                               : row.topo == T::MIXED  ? mixed_plan(*d)
                                                       : plan_for(*d);
        CHECK(plan.active_route == row.active);
        for (const Wall& w : row.walls) {
            CAPTURE(w.route, w.span);
            const int index = w.route == kActive   ? plan.active_route
                              : w.route == kTrunk  ? plan.trunk_route
                              : w.route == kBypass ? plan.bypass_route
                                                   : w.route;
            REQUIRE(index >= 0);
            const Route& r = plan.routes[index];
            int span = w.span < 0 ? r.path.count + w.span : w.span;
            if (w.span == kBus) {
                span = 0;
                while (span < r.path.count && seg_start(r.path.segs[span]).y < 40 - 0.01f)
                    ++span;
            }
            if (w.span == kAny) {
                bool found = false;
                for (int i = 0; i < r.path.count; i++)
                    found |= r.style[i].wall == w.wall;
                CHECK(found == w.is);
            } else {
                REQUIRE((span >= 0 && span < r.path.count));
                CHECK(r.style[span].wall == w.wall);
                // The bus run past the last sensor reached is plain and empty.
                if (w.span == kBus && w.wall == W::Plain)
                    CHECK_FALSE(r.style[span].filled);
            }
        }
        for (const Band& b : row.bands) {
            const float y = b.y == kLoad ? load_band_y(*d, row.active) : b.y;
            const SensorBand* band = band_at(plan, static_cast<float>(b.x), y);
            REQUIRE(band != nullptr);
            CHECK(band->state == b.state);
        }
        if (row.active < 0 && row.topo == T::HUB && !d->bypass_active)
            CHECK_FALSE(plan.routes[plan.trunk_route].style[0].filled);
        if (d->bypass_active) {
            const Route& b = plan.routes[plan.bypass_route];
            REQUIRE(b.path.count == 5);
            CHECK(near(seg_end(b.path.segs[3]), 200, 272));
            for (int i = 0; i < 5; i++)
                CHECK(b.style[i].filled);
        }
    }
}

TEST_CASE("FilamentPath plan: a lane's own error shows off the active route",
          "[filament-path][plan][lane_error]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    d->slot_filament_states[3] = {PathSegment::LANE, kSlotColors[3]};
    d->slot_has_error[3] = true;
    d->slot_has_error[2] = true; // no filament in it
    const PathPlan& plan = plan_for(*d);

    // Lane 3 stopped at its load sensor: that band and the LANE spans are errors.
    const SensorBand* load = band_at(plan, 350, load_band_y(*d, 3));
    REQUIRE(load != nullptr);
    CHECK(load->state == BandState::Error);
    CHECK(band_at(plan, 350, 40)->state == BandState::Loaded);
    const auto reddened = [&](int route) {
        const Route& r = plan.routes[route];
        for (int i = 0; i < r.path.count; i++)
            if (r.style[i].wall == TubeWall::Error)
                return true;
        return false;
    };
    CHECK(reddened(3));
    // Lane 2 has no filament: the error marks its spool run.
    CHECK(plan.routes[2].style[0].wall == TubeWall::Error);
    CHECK_FALSE(reddened(plan.active_route));
}

TEST_CASE("FilamentPath plan: the mounted PARALLEL tool is one active stroke",
          "[filament-path][plan][parallel]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    load_active(*d, 2, PathSegment::NOZZLE);
    d->slot_filament_states[0] = {PathSegment::TOOLHEAD, kSlotColors[0]};
    const PathPlan& plan = parallel_plan(*d);

    REQUIRE(plan.active_route == 2);
    Stroke strokes[16];
    REQUIRE(coalesce(plan.routes[2], strokes, 16) == 1);
    CHECK(strokes[0].style.wall == TubeWall::Active);
    CHECK(strokes[0].style.filled);
    const SensorBand* mounted = head_dot_at(plan, 250);
    REQUIRE(mounted != nullptr);
    CHECK(mounted->state == BandState::Active);

    // A docked tool loaded to its sensor keeps a band in its own color.
    const SensorBand* docked = head_dot_at(plan, 50);
    REQUIRE(docked != nullptr);
    CHECK(docked->state == BandState::Loaded);
    CHECK(lv_color_eq(docked->fill, lv_color_hex(kSlotColors[0])));
}

TEST_CASE("FilamentPath plan: an empty active lane fills nothing and does not glow",
          "[filament-path][plan][empty-lane]") {
    // The active filament segment reads SPOOL, nothing past the spool.
    const struct {
        const char* name;
        helix::PathTopology topo;
        int lane;
    } rows[] = {{"PARALLEL mounted tool", helix::PathTopology::PARALLEL, 0},
                {"MIXED direct lane", helix::PathTopology::MIXED, 0},
                {"HUB lane", helix::PathTopology::HUB, 1},
                {"LINEAR gate", helix::PathTopology::LINEAR, 2}};
    for (const auto& row : rows) {
        INFO(row.name);
        auto d = make_data(row.topo);
        d->slot_is_hub_routed[2] = d->slot_is_hub_routed[3] =
            row.topo == helix::PathTopology::MIXED;
        load_active(*d, row.lane, PathSegment::SPOOL);
        const auto planned = [&]() -> const PathPlan& {
            return row.topo == helix::PathTopology::PARALLEL ? parallel_plan(*d)
                   : row.topo == helix::PathTopology::MIXED  ? mixed_plan(*d)
                                                             : plan_for(*d);
        };
        const Route& r = planned().routes[row.lane];
        REQUIRE(r.path.count > 0);
        for (int i = 0; i < r.path.count; i++) {
            CHECK_FALSE(r.style[i].filled);
            CHECK(r.style[i].wall == TubeWall::Plain);
        }
        if (row.topo == helix::PathTopology::PARALLEL) {
            const SensorBand* b = head_dot_at(planned(), 50);
            REQUIRE(b != nullptr);
            CHECK(b->state == BandState::Empty);
        }
        // A slot reporting filament at its spool that no sensor reads fills nothing either.
        d->slot_filament_states[row.lane] = {PathSegment::SPOOL, kSlotColors[row.lane]};
        CHECK(filled_prefix(planned().routes[row.lane]).count == 0);
    }
    // A strand in the path counts even before the slot reports it.
    auto d = make_data(helix::PathTopology::PARALLEL);
    load_active(*d, 0, PathSegment::TOOLHEAD);
    CHECK(parallel_plan(*d).routes[0].style[0].filled);
}

TEST_CASE("FilamentPath plan: MIXED direct lanes and the hub trunk reach a nozzle",
          "[filament-path][plan][mixed]") {
    auto d = make_data(helix::PathTopology::MIXED);
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;
    const PathPlan& plan = mixed_plan(*d);
    const float inlet = mixed_inlet_y(*d);

    int at_nozzle = 0;
    for (int i = 0; i < plan.route_count; i++) {
        const Route& r = plan.routes[i];
        REQUIRE(r.path.count > 0);
        CHECK(contiguous(r.path));
        at_nozzle += std::fabs(seg_end(r.path.segs[r.path.count - 1]).y - inlet) < 0.01f;
    }
    CHECK(at_nozzle == 3);
    for (int i : {2, 3}) {
        const Route& r = plan.routes[i];
        CHECK(seg_end(r.path.segs[r.path.count - 1]).y == Catch::Approx(137));
    }
    REQUIRE(plan.trunk_route >= 0);
    const Route& t = plan.routes[plan.trunk_route];
    CHECK(near(seg_start(t.path.segs[0]), 300, 175));
    CHECK(near(seg_end(t.path.segs[t.path.count - 1]), 300, inlet));
    CHECK(plan.band_count == 4);
}

TEST_CASE("FilamentPath plan: the MIXED trunk fills from the first hub lane at the nozzle",
          "[filament-path][plan][mixed]") {
    auto d = make_data(helix::PathTopology::MIXED);
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;

    SECTION("no hub lane at the nozzle: empty") {
        d->slot_filament_states[2] = {PathSegment::TOOLHEAD, kSlotColors[2]};
        const PathPlan& plan = mixed_plan(*d);
        CHECK_FALSE(plan.routes[plan.trunk_route].style[0].filled);
    }
    SECTION("the lane at the nozzle colors it, not an earlier staged lane") {
        d->slot_filament_states[2] = {PathSegment::TOOLHEAD, kSlotColors[2]};
        d->slot_filament_states[3] = {PathSegment::NOZZLE, kSlotColors[3]};
        const PathPlan& plan = mixed_plan(*d);
        const SpanStyle t = plan.routes[plan.trunk_route].style[0];
        CHECK(t.filled);
        CHECK(lv_color_eq(t.bore, lv_color_hex(kSlotColors[3])));
    }
    SECTION("two lanes at the nozzle: the first wins") {
        d->slot_filament_states[2] = {PathSegment::NOZZLE, kSlotColors[2]};
        d->slot_filament_states[3] = {PathSegment::NOZZLE, kSlotColors[3]};
        const PathPlan& plan = mixed_plan(*d);
        CHECK(
            lv_color_eq(plan.routes[plan.trunk_route].style[0].bore, lv_color_hex(kSlotColors[2])));
    }
}

TEST_CASE("FilamentPath plan: the fitted hub stays on the canvas and catches every lane",
          "[filament-path][plan][hub-fit]") {
    struct Canvas {
        const char* name;
        int32_t w, h;
    };
    const Canvas canvas =
        GENERATE(Canvas{"micro 285x138", 285, 138}, Canvas{"800x480 470x294", 470, 294});
    const int count = GENERATE(2, 4, 8);
    CAPTURE(canvas.name, count);

    auto d = make_data(helix::PathTopology::HUB);
    d->slot_count = count;
    for (int i = 0; i < count; i++)
        d->slot_has_prep_sensor[i] = true;
    BaseGeometry g;
    g.width = canvas.w;
    g.height = canvas.h;
    g.slot_count = count;
    for (int i = 0; i < count; i++)
        g.slot_x[i] = (int32_t)(canvas.w * (i + 0.5f) / count);
    g.center_x = (g.slot_x[0] + g.slot_x[count - 1]) / 2;
    const LinearHubFrame f = compute_linear_hub_frame(*d, g, linear_hub_nozzle_y(*d, g) - 31);
    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);

    const lv_area_t box = hub_box_drawn_area(*d, g, f);
    CAPTURE(box.x1, box.x2, box.y1, box.y2);
    CHECK(box.x1 >= 0);
    CHECK(box.x2 <= canvas.w);
    // Every lane ends on the hub box as drawn: its face, or its top.
    for (int i = 0; i < count; i++) {
        const Route& r = plan.routes[i];
        const pg::PathPoint end = seg_end(r.path.segs[r.path.count - 1]);
        CAPTURE(i, end.x, end.y);
        CHECK(near(end, f.hub_bus[i].pts[2].x, f.hub_bus[i].pts[2].y));
        CHECK(end.x >= (float)box.x1);
        CHECK(end.x <= (float)box.x2);
        CHECK(end.y >= (float)box.y1);
        CHECK(end.y <= (float)box.y2);
    }
}

// Off-page stubs

namespace {

LinearHubFrame frame_with_offpage(FilamentPathData& d, int before, bool before_drying, int after,
                                  bool after_drying, const BaseGeometry& g = geometry()) {
    d.offpage_before = before;
    d.offpage_before_drying = before_drying;
    d.offpage_after = after;
    d.offpage_after_drying = after_drying;
    return compute_linear_hub_frame(d, g, kGlyphTop);
}

} // namespace

TEST_CASE("FilamentPath offpage: stubs stand for the units off each side, and move nothing",
          "[filament-path][plan][offpage]") {
    const struct {
        int before;
        bool before_drying;
        int after;
        bool after_drying;
    } rows[] = {{0, false, 0, false},
                {2, false, 0, false},
                {0, false, 7, true},
                {2, false, 7, true},
                {2, true, 7, false}};
    // Only a hub box carries stubs.
    enum Box { kHub, kLinear, kHubOnHead };
    for (const Box box : {kHub, kLinear, kHubOnHead}) {
        auto d = make_data(box == kLinear ? helix::PathTopology::LINEAR : helix::PathTopology::HUB);
        d->hub_on_toolhead = box == kHubOnHead;
        for (const auto& row : rows) {
            CAPTURE(box, row.before, row.before_drying, row.after, row.after_drying);
            const LinearHubFrame f =
                frame_with_offpage(*d, row.before, row.before_drying, row.after, row.after_drying);
            CHECK(f.stubs[0].present == (box == kHub && row.before > 0));
            CHECK(f.stubs[1].present == (box == kHub && row.after > 0));
            if (box != kHub)
                continue;
            if (row.before > 0) {
                CHECK(f.stubs[0].count == row.before);
                CHECK(f.stubs[0].drying == row.before_drying);
            }
            if (row.after > 0) {
                CHECK(f.stubs[1].count == row.after);
                CHECK(f.stubs[1].drying == row.after_drying);
            }
        }
    }
    // The lanes and the hub keep their places from page to page.
    auto d = make_data(helix::PathTopology::HUB);
    const LinearHubFrame left_only = frame_with_offpage(*d, 3, false, 0, false);
    const LinearHubFrame right_only = frame_with_offpage(*d, 0, false, 3, false);
    const LinearHubFrame both = frame_with_offpage(*d, 2, false, 2, false);
    CHECK(left_only.hub_box_w == right_only.hub_box_w);
    CHECK(left_only.hub_box_w == both.hub_box_w);
    CHECK(left_only.center_x == both.center_x);
    CHECK(left_only.hub_y == both.hub_y);
    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        for (int k = 0; k < 4; k++) {
            CHECK(left_only.hub_bus[i].pts[k].x == Catch::Approx(both.hub_bus[i].pts[k].x));
            CHECK(left_only.hub_bus[i].pts[k].y == Catch::Approx(both.hub_bus[i].pts[k].y));
            CHECK(right_only.hub_bus[i].pts[k].x == Catch::Approx(both.hub_bus[i].pts[k].x));
        }
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath offpage: a tap on a chip pages to its side, nothing crosses a tube",
                 "[filament-path][plan][offpage]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_offpage_units(w, 2, false, 3, true);
    static int tapped = -1;
    tapped = -1;
    ui_filament_path_canvas_set_offpage_callback(
        w, [](int side, void*) { tapped = side; }, nullptr);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.hub_valid);
    for (int side = 0; side < 2; ++side) {
        CAPTURE(side);
        REQUIRE(d->hits.offpage_valid[side]);
        const lv_area_t& chip = d->hits.offpage[side];
        // Beside the hub on its own side, hung under the bus the lanes run in on.
        if (side == 0)
            CHECK(chip.x2 < d->hits.hub.x1);
        else
            CHECK(chip.x1 > d->hits.hub.x2);
        CHECK(chip.y1 > (d->hits.hub.y1 + d->hits.hub.y2) / 2 + d->theme.tube_gauge / 2);
    }
    UITest::init(test_screen());
    const lv_area_t right = d->hits.offpage[1];
    REQUIRE(UITest::click_at((right.x1 + right.x2) / 2, (right.y1 + right.y2) / 2));
    process_lvgl(20);
    CHECK(tapped == 1);
    UITest::cleanup();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a sloped hub's tap target is its drawn box; no lane crosses a chip",
                 "[filament-path][plan][offpage][hits][bus]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(H, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_buffer_info(w, true, 0);
    ui_filament_path_canvas_set_offpage_units(w, 2, false, 3, false);
    static int hub_taps;
    static int buffer_taps;
    hub_taps = buffer_taps = 0;
    ui_filament_path_canvas_set_hub_callback(w, [](lv_point_t, void*) { ++hub_taps; }, nullptr);
    ui_filament_path_canvas_set_buffer_callback(w, [](void*) { ++buffer_taps; }, nullptr);
    // The unit's edge steps down to the right, as a unit drawn in perspective, its lowest point
    // 60 px under the top of a row of four 100 px slots.
    lv_obj_t* grid = lv_obj_create(test_screen());
    lv_obj_set_size(grid, W, 40);
    lv_obj_set_style_pad_all(grid, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW);
    for (int i = 0; i < 4; ++i)
        lv_obj_set_size(lv_obj_create(grid), 100, 40);
    ui_filament_path_canvas_set_slot_grid(w, grid);
    ui_filament_path_canvas_set_lane_entry(w, 60);
    for (int i = 0; i < 4; ++i) {
        ui_filament_path_canvas_set_lane_entry_rise(w, i, 20 * (3 - i));
        ui_filament_path_canvas_set_lane_band_drop(w, i, 12);
    }
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    const LinearHubFrame f = widget_frame(w);
    REQUIRE(f.hub_face);
    REQUIRE(f.hub_face->slope > 0.0f);
    REQUIRE(d->hits.hub_valid);
    const BaseGeometry g = compute_base_geometry(w, d);
    CHECK(area_eq(d->hits.hub, hub_box_drawn_area(*d, g, f)));

    // The buffer's meter shears with the face: its tap target spans the face's full height at
    // both of the meter's ends, inside the box's tap target.
    REQUIRE(f.buffer_in_hub);
    REQUIRE(d->hits.buffer_valid);
    {
        const lv_area_t& m = d->hits.buffer;
        const float cx = (float)(d->hits.hub.x1 + d->hits.hub.x2) / 2.0f;
        REQUIRE(f.hub_face->slope * (float)(m.x2 - m.x1) > 3.0f);
        for (const int32_t x : {m.x1, m.x2}) {
            CAPTURE(x, m.y1, m.y2);
            const float top = (float)(f.hub_y - f.hub_h / 2) + f.hub_face->slope * ((float)x - cx);
            const float bottom =
                (float)(f.hub_y + f.hub_h / 2) + f.hub_face->slope * ((float)x - cx);
            CHECK((float)m.y1 <= top + 1.0f);
            CHECK((float)m.y2 >= bottom - 1.0f);
        }
        CHECK(m.y1 >= d->hits.hub.y1);
        CHECK(m.y2 <= d->hits.hub.y2);
    }
    {
        // A tap on the meter's sheared middle opens the buffer; one on the gear at the face's
        // right end opens the hub's menu.
        const lv_area_t m = d->hits.buffer;
        const lv_area_t hub = d->hits.hub;
        const float cx = (float)(hub.x1 + hub.x2) / 2.0f;
        const auto on_face = [&](int32_t x) {
            return (int32_t)std::lround((float)f.hub_y + f.hub_face->slope * ((float)x - cx));
        };
        UITest::init(test_screen());
        const int32_t mx = (m.x1 + m.x2) / 2;
        REQUIRE(UITest::click_at(mx, on_face(mx)));
        process_lvgl(20);
        CHECK(buffer_taps == 1);
        CHECK(hub_taps == 0);
        const int32_t gx = hub.x2 - 8;
        REQUIRE(UITest::click_at(gx, on_face(gx)));
        process_lvgl(20);
        CHECK(hub_taps == 1);
        CHECK(buffer_taps == 1);
        UITest::cleanup();
    }
    {
        // The sheared meter is drawn again when the buffer moves, and only then.
        const int built = d->hub_meter_shear.builds();
        const int label_built = d->hub_label_shear.builds();
        REQUIRE(built > 0);
        const int renders = d->layers.render_count;
        layered_mark_dirty(w);
        render(*this, w);
        REQUIRE(d->layers.render_count > renders);
        CHECK(d->hub_meter_shear.builds() == built);
        ui_filament_path_canvas_set_buffer_bias(w, 0.8f);
        render(*this, w);
        CHECK(d->hub_meter_shear.builds() == built + 1);
        CHECK(d->hub_label_shear.builds() == label_built);
        // A canvas giving up its buffer gives up the sheared pieces' with it.
        layered_release_buffer(get_data(w));
        CHECK(d->hub_meter_shear.image() == nullptr);
        CHECK(d->hub_label_shear.image() == nullptr);
    }

    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);
    const float half = (float)d->theme.tube_gauge / 2.0f;
    for (int side = 0; side < 2; ++side) {
        CAPTURE(side);
        REQUIRE(d->hits.offpage_valid[side]);
        const lv_area_t& chip = d->hits.offpage[side];
        // Hung under the bus, it stands clear above the bypass merge and the head's band.
        CHECK(chip.y2 < f.bypass_merge_y - d->theme.tube_gauge / 2);
        CHECK(chip.y2 < f.toolhead_y - f.sensor_r);
        for (int i = 0; i < 4; ++i) {
            CAPTURE(i);
            const pg::FilamentPath& p = plan.routes[i].path;
            const float len = pg::path_length(p);
            int on_chip = 0;
            for (int k = 0; k <= 600; ++k) {
                const pg::PathPoint q = pg::path_point_at(p, len * (float)k / 600.0f);
                on_chip += q.x >= (float)chip.x1 - half && q.x <= (float)chip.x2 + half &&
                           q.y >= (float)chip.y1 - half && q.y <= (float)chip.y2 + half;
            }
            CHECK(on_chip == 0);
        }
    }
}

namespace {
/// A HUB unit drawn in perspective: its edge steps down @p step px a lane to the right, each
/// lane's band dropped under it, the canvas as tall as the path asks.
struct SlopedHub {
    std::unique_ptr<FilamentPathData> d;
    BaseGeometry g;
    LinearHubFrame f;
};
SlopedHub sloped_hub(int32_t step, const lv_font_t* label_font = nullptr) {
    SlopedHub s{make_data(helix::PathTopology::HUB), geometry(), {}};
    s.d->theme.label_font = label_font;
    s.d->view_hub_h = 24;
    s.d->view_unit = 10.0f;
    s.d->buffer_in_hub = true;
    s.d->buffer_present = true;
    for (int i = 0; i < 4; i++) {
        s.d->lane_entry_rise[i] = step * (3 - i);
        s.d->lane_band_drop[i] = 12;
    }
    s.g.lane_entry_y = 60;
    s.g.height = linear_hub_required_height(*s.d, s.g);
    s.f = compute_linear_hub_frame(*s.d, s.g);
    return s;
}

/// The y of the line through (@p x0, @p y0) at slope @p k, at @p x.
float line_y(float x0, float y0, float k, float x) {
    return y0 + k * (x - x0);
}
} // namespace

TEST_CASE("FilamentPath: lanes staged at an ACE's hub fill to its inlet; only the loaded one glows",
          "[filament-path][plan][bus][sensor_bound]") {
    SlopedHub s = sloped_hub(12);
    FilamentPathData& d = *s.d;
    d.art_sensors = true;
    d.buffer_present = false;
    d.buffer_in_hub = false;
    // Lanes 1 and 2 staged at the hub, lane 3 loaded through to the head.
    d.slot_filament_states[1] = {PathSegment::LANE, kSlotColors[1]};
    d.slot_filament_states[2] = {PathSegment::LANE, kSlotColors[2]};
    d.slot_filament_states[3] = {PathSegment::NOZZLE, kSlotColors[3]};
    load_active(d, 3, PathSegment::NOZZLE);
    static PathPlan plan;
    const auto replan = [&](helix::ui::LoadSensorPlace place) {
        for (int i = 0; i < 4; ++i)
            d.slot_load_sensor[i] = place;
        s.f = compute_linear_hub_frame(d, s.g);
        plan_linear_hub(s.f, d, s.g, plan);
    };
    const auto filled_end = [&](int lane) {
        const pg::FilamentPath filled = filled_prefix(plan.routes[lane]);
        REQUIRE(filled.count > 0);
        return seg_end(filled.segs[filled.count - 1]);
    };
    const auto glows = [&](int lane) {
        for (int k = 0; k < plan.routes[lane].path.count; ++k)
            if (plan.routes[lane].style[k].wall == TubeWall::Active)
                return true;
        return false;
    };

    // An ACE's staged lane fills down its drop and along the bus to the hub's face, in its own
    // color, with a plain wall.
    replan(helix::ui::LoadSensorPlace::HubInlet);
    for (const int i : {1, 2}) {
        CAPTURE(i);
        CHECK(near(filled_end(i), s.f.hub_bus[i].pts[2].x, s.f.hub_bus[i].pts[2].y, 0.5f));
        CHECK_FALSE(glows(i));
        for (int k = 0; k < plan.routes[i].path.count; ++k)
            if (plan.routes[i].style[k].filled)
                CHECK(lv_color_eq(plan.routes[i].style[k].bore, lv_color_hex(kSlotColors[i])));
    }
    // The loaded lane fills on through the hub to the head, glows and is painted over them.
    CHECK(near(filled_end(3), (float)s.f.center_x, (float)s.f.inlet_y, 0.5f));
    CHECK(glows(3));
    CHECK((plan.top_route >= 0 ? plan.top_route : plan.active_route) == 3);

    // A Box Turtle's lane, the same readings: its load switch at the lane's exit stops it on the
    // stub there.
    replan(helix::ui::LoadSensorPlace::LaneExit);
    CHECK(near(filled_end(1), (float)s.g.slot_x[1], (float)lane_band_y(d, s.f, 1), 0.5f));
}

TEST_CASE("FilamentPath: a path keeping its bypass's room lays out the same drawn or not",
          "[filament-path][plan][bus][no-jump]") {
    // A pass-through unit whose four outlets stand close together, as an HTLF's do.
    static const helix::ui::tray::RailFaceArt kArt{4,         1.69235f, 0.44159f, 0.10514f,
                                                   -0.00212f, 0.44159f, 0.99392f};
    const bool through_art = GENERATE(false, true);
    const bool buffer = GENERATE(false, true);
    const bool scaled = GENERATE(false, true);
    // Short canvases too, where the art, the hub and the buffer give up their room.
    const int shrink = GENERATE(0, 15, 30, 45);
    CAPTURE(through_art, buffer, scaled, shrink);
    auto d = make_data(helix::PathTopology::HUB);
    d->buffer_present = buffer;
    if (through_art)
        d->rail_art = &kArt;
    if (scaled) {
        d->view_hub_h = 24;
        d->view_unit = 10.0f;
    }
    BaseGeometry g = geometry();
    const auto laid_out = [&](bool shown, bool room) {
        d->show_bypass = shown;
        d->bypass_room = room;
        BaseGeometry at = g;
        at.height = linear_hub_required_height(*d, g) * (100 - shrink) / 100;
        const LinearHubFrame f = compute_linear_hub_frame(*d, at);
        return std::array<int32_t, 12>{
            at.height,   f.hub_y,     f.buffer_y, f.toolhead_y, f.nozzle_y,       f.bypass_merge_y,
            f.through.y, f.through.h, f.output_y, f.has_buffer, f.sync_on_output, f.tool_scale};
    };
    const auto drawn = laid_out(true, true);
    // Whether the bypass is drawn moves a ratio layout's path where it keeps no room for it.
    if (!scaled && shrink == 0)
        REQUIRE(laid_out(false, false) != drawn);
    CHECK(laid_out(false, true) == drawn);
    CHECK(laid_out(true, false) == drawn);
}

TEST_CASE("FilamentPath: the hub stands on its lanes' bus, each lane ending at its near face",
          "[filament-path][plan][bus]") {
    const int32_t step = GENERATE(0, 12, 25);
    CAPTURE(step);
    const SlopedHub s = sloped_hub(step);
    const LinearHubFrame& f = s.f;
    REQUIRE(f.hub_face);
    // Drawn in the unit's perspective: the hub's slope is the bus's, the unit edge's.
    CHECK(f.hub_face->slope == Catch::Approx(unit_edge_slope(*s.d, s.g)));
    CHECK((step == 0) == (f.hub_face->slope == 0.0f));

    const lv_area_t box = hub_box_drawn_area(*s.d, s.g, f);
    const float cx = (float)(box.x1 + box.x2) / 2.0f;
    const float k = f.hub_face->slope;
    const float drop = f.hub_bus[0].pts[1].y - f.hub_bus[0].pts[0].y;
    int left = 0, right = 0;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const pg::PathPoint* p = f.hub_bus[i].pts;
        // Down from its start, never back up.
        CHECK(p[1].y >= p[0].y);
        CHECK(p[2].y >= p[0].y);
        // Inside the hub to its center, the bus's crossing of its middle.
        CHECK(p[3].x == Catch::Approx(cx));
        CHECK(p[3].y == Catch::Approx((float)f.hub_y));
        if (p[0].x < (float)box.x1 || p[0].x > (float)box.x2) {
            // Onto the bus, all the same drop, and along it to the hub's near side face.
            CHECK(p[1].y - p[0].y == Catch::Approx(drop).margin(0.01));
            CHECK(p[1].y == Catch::Approx(line_y(cx, (float)f.hub_y, k, p[1].x)).margin(0.01));
            CHECK(p[2].y == Catch::Approx(line_y(cx, (float)f.hub_y, k, p[2].x)).margin(0.01));
            CHECK(p[2].x == (float)(p[0].x < cx ? box.x1 : box.x2));
            (p[0].x < cx ? left : right)++;
        } else {
            // Over the hub: straight down into its top edge, sheared with the bus.
            CHECK(p[2].x == p[0].x);
            CHECK(
                p[2].y ==
                Catch::Approx(line_y(cx, (float)(f.hub_y - f.hub_h / 2), k, p[2].x)).margin(0.01));
        }
    }
    CHECK(left > 0);
    CHECK(right > 0);
    // The drawn box's corners reach the slope's rise over half its width past its middle.
    const int32_t reach = (int32_t)std::ceil(std::fabs(k) * (float)((box.x2 - box.x1) / 2));
    CHECK(box.y1 == f.hub_y - f.hub_h / 2 - reach);
    CHECK(box.y2 == f.hub_y + f.hub_h / 2 + reach);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath taps: a finger-sized hub, meter or chip never takes a lane's tap",
                 "[filament-path][canvas][offpage]") {
    // As short as the unit view's path on a small screen, under its view scale: the hub, its
    // meter and the chips beside it stand closest to the lanes' row here. Five lanes span the
    // canvas so one falls over the hub/meter and the flanking ones over the off-page chips.
    constexpr int32_t kShortH = 110;
    constexpr int kSlots = 5;
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    lv_obj_set_size(w, W, kShortH);
    ui_filament_path_canvas_set_slot_count(w, kSlots);
    ui_filament_path_canvas_set_slot_width(w, W / kSlots);
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(kShortH, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_buffer_info(w, true, 0);
    ui_filament_path_canvas_set_offpage_units(w, 1, false, 1, false);
    static int slot = -1;
    static int other = 0;
    slot = -1;
    other = 0;
    ui_filament_path_canvas_set_slot_callback(w, [](int s, void*) { slot = s; }, nullptr);
    ui_filament_path_canvas_set_hub_callback(w, [](lv_point_t, void*) { ++other; }, nullptr);
    ui_filament_path_canvas_set_buffer_callback(w, [](void*) { ++other; }, nullptr);
    ui_filament_path_canvas_set_offpage_callback(w, [](int, void*) { ++other; }, nullptr);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.hub_valid);
    REQUIRE(d->hits.buffer_valid);
    REQUIRE(d->hits.offpage_valid[0]);
    REQUIRE(d->hits.offpage_valid[1]);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    // The lowest row of the lane tap zone that still stands above the drawn hub, meter and
    // off-page chips: a tap on a drawn widget belongs to it, while its 44px finger target
    // must yield to a lane's own tap zone.
    const int32_t lane_bottom =
        c.y1 + (int32_t)(lv_area_get_height(&c) * kPrepYRatio) + kEntryHitMarginBottom;
    const int32_t widgets_top = LV_MIN(LV_MIN(d->hits.hub.y1, d->hits.buffer.y1),
                                       LV_MIN(d->hits.offpage[0].y1, d->hits.offpage[1].y1));
    const int32_t y = LV_MIN(lane_bottom, widgets_top - 1);
    REQUIRE(y >= c.y1 + (int32_t)(lv_area_get_height(&c) * kEntryYRatio) - kEntryHitMarginTop);

    // Setup check: every widget's finger target reaches at least one lane click point at row y,
    // and none of their drawn boxes covers any lane click point.
    const lv_point_t now{c.x1, c.y1};
    const auto reaches_lane_only_by_halo = [&](const lv_area_t& box) {
        bool halo_hit = false;
        bool drawn_hit = false;
        for (int i = 0; i < kSlots; ++i) {
            const lv_point_t p{c.x1 + get_slot_x(d, i, c.x1), y};
            if (helix::ui::recorded_box_hit(p, box, d->hits.origin, now, 0))
                drawn_hit = true;
            if (helix::ui::recorded_box_hit(p, box, d->hits.origin, now, 4,
                                            helix::ui::kPathFingerPx))
                halo_hit = true;
        }
        return halo_hit && !drawn_hit;
    };
    REQUIRE(reaches_lane_only_by_halo(d->hits.hub));
    REQUIRE(reaches_lane_only_by_halo(d->hits.buffer));
    REQUIRE(reaches_lane_only_by_halo(d->hits.offpage[0]));
    REQUIRE(reaches_lane_only_by_halo(d->hits.offpage[1]));

    UITest::init(test_screen());
    for (int i = 0; i < kSlots; ++i) {
        CAPTURE(i);
        slot = -1;
        REQUIRE(UITest::click_at(c.x1 + get_slot_x(d, i, c.x1), y));
        process_lvgl(20);
        CHECK(slot == i);
    }
    CHECK(other == 0);
    UITest::cleanup();
}

// A hub that feeds no toolhead

namespace {

// The lowest point any route reaches.
float deepest_route_y(const PathPlan& plan) {
    float y = -1e9f;
    for (int ri = 0; ri < plan.route_count; ri++) {
        const pg::FilamentPath& p = plan.routes[ri].path;
        for (int i = 0; i < p.count; i++)
            y = std::max({y, seg_start(p.segs[i]).y, seg_end(p.segs[i]).y});
    }
    return y;
}

} // namespace

TEST_CASE("FilamentPath plan: a hub that feeds no toolhead ends at the hub",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->buffer_present = true;
    d->show_bypass = true;
    load_active(*d, 1, PathSegment::HUB);

    SECTION("feeding a toolhead, the trunk and the bypass run below the hub") {
        const PathPlan& plan = plan_for(*d);
        CHECK(deepest_route_y(plan) > 140.5f);
        CHECK(plan.bypass_route >= 0);
        CHECK(band_at(plan, 200, kGlyphTop - 4) != nullptr); // the toolhead band, over the head
    }

    SECTION("feeding none, nothing is drawn below the hub output") {
        d->feeds_toolhead = false;
        const PathPlan& plan = plan_for(*d);
        REQUIRE(plan.active_route >= 0);
        const Route& r = plan.routes[plan.active_route];
        REQUIRE(r.path.count > 0);
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, 140));
        CHECK(deepest_route_y(plan) <= 140.01f);
        CHECK(plan.trunk_route == -1);
        CHECK(plan.bypass_route == -1);
        // The hub's own output sensor stays on the box edge; the toolhead's is gone.
        const SensorBand* out = band_at(plan, 200, kHubOutputBandY);
        REQUIRE(out != nullptr);
        CHECK(out->on_box_edge);
        CHECK(band_at(plan, 200, 272) == nullptr);
        CHECK(band_at(plan, 200, 232) == nullptr);
    }

    SECTION("feeding none with no lane loaded, there is no idle trunk") {
        d->feeds_toolhead = false;
        d->active_slot = -1;
        const PathPlan& plan = plan_for(*d);
        CHECK(plan.trunk_route == -1);
        CHECK(plan.bypass_route == -1);
        CHECK(deepest_route_y(plan) <= 140.01f);
        CHECK(band_at(plan, 200, kHubOutputBandY) != nullptr);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: a hub that feeds no toolhead has no toolhead",
                 "[filament-path][plan][hits]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_buffer_info(w, true, 0);
    ui_filament_path_canvas_set_show_bypass(w, true);
    ui_filament_path_canvas_set_bypass_callback(w, [](void*) {}, nullptr);
    render(*this, w);

    lv_area_t box{};
    int32_t mx = 0;
    int32_t my = 0;
    REQUIRE(ui_filament_path_canvas_get_toolhead_box(w, &box));
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(w, &mx, &my));
    REQUIRE(get_data(w)->hits.bypass_valid);
    REQUIRE(get_data(w)->hits.buffer_valid);
    CHECK(ui_filament_path_canvas_get_feeds_toolhead(w));

    ui_filament_path_canvas_set_feeds_toolhead(w, false);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    CHECK_FALSE(ui_filament_path_canvas_get_feeds_toolhead(w));
    CHECK_FALSE(ui_filament_path_canvas_get_toolhead_box(w, &box));
    CHECK_FALSE(ui_filament_path_canvas_get_bypass_merge_pos(w, &mx, &my));
    CHECK_FALSE(d->hits.bypass_valid);
    CHECK_FALSE(d->hits.buffer_valid);
    CHECK(d->hits.hub_valid);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: a unit view ends where the overview ends it",
                 "[filament-path][plan]") {
    // Unit 0 names no tool, extruder or hub label: on a printer with two
    // nozzles the overview joins it to neither. Units 1 and 2 feed extruder1
    // and extruder2.
    helix::AmsSystemInfo info;
    info.type = helix::AmsType::ACE;
    for (int u = 0; u < 3; ++u) {
        helix::AmsUnit unit;
        unit.unit_index = u;
        unit.slot_count = 4;
        unit.first_slot_global_index = 4 * u;
        unit.topology = helix::PathTopology::HUB;
        for (int s = 0; s < 4; ++s) {
            helix::SlotInfo slot;
            slot.slot_index = s;
            slot.global_index = 4 * u + s;
            slot.mapped_tool = u == 0 ? -1 : u;
            slot.extruder_name = u == 0 ? "" : "extruder" + std::to_string(u);
            unit.slots.push_back(slot);
        }
        info.units.push_back(unit);
    }
    info.total_slots = 12;

    helix::AmsBackendMock backend(12);
    REQUIRE(backend.get_unit_topology(0) == helix::PathTopology::LINEAR);
    REQUIRE_FALSE(backend.hub_on_toolhead());
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));

    ams_detail_setup_path_canvas(w, nullptr, 0, &backend, info);
    CHECK_FALSE(ui_filament_path_canvas_get_feeds_toolhead(w));

    ams_detail_setup_path_canvas(w, nullptr, 1, &backend, info);
    CHECK(ui_filament_path_canvas_get_feeds_toolhead(w));

    ams_detail_setup_path_canvas(w, nullptr, 0, &backend, info);
    REQUIRE_FALSE(ui_filament_path_canvas_get_feeds_toolhead(w));
    // The all-units view always ends at a toolhead.
    ams_detail_setup_path_canvas(w, nullptr, -1, &backend, info);
    CHECK(ui_filament_path_canvas_get_feeds_toolhead(w));

    SECTION("the bypass spool stays off a path that ends at its hub") {
        auto& ams = helix::AmsState::instance();
        ams.init_subjects(true);
        info.supports_bypass = true;
        helix::SlotInfo spool;
        spool.color_rgb = 0x3366CC;
        spool.material = "PETG";
        helix::AmsStateTestAccess::seed_external_spool(spool);

        ams_detail_setup_path_canvas(w, nullptr, 1, &backend, info);
        REQUIRE(get_data(w)->bypass_has_spool);
        ams_detail_setup_path_canvas(w, nullptr, 0, &backend, info);
        CHECK_FALSE(get_data(w)->bypass_has_spool);

        ams.clear_external_spool_info();
    }
    SECTION("a unit whose own tool holds one of its lanes gives that lane the trunk") {
        helix::test::StartedAfc<> rig(helix::test::afc_rig("torture"));
        const helix::AmsSystemInfo rig_info = rig.get_system_info();
        REQUIRE(rig_info.units.at(3).first_slot_global_index == 10); // EMU 1; lane1 is current
        ams_detail_setup_path_canvas(w, nullptr, 3, &rig, rig_info);
        CHECK((get_data(w)->active_slot == 1 && get_data(w)->filament_color == 0xDD00FF &&
               get_data(w)->filament_segment == static_cast<int>(PathSegment::NOZZLE)));
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a bypass spool placed larger and further right moves its tube "
                 "and keeps the selector bar clear of it",
                 "[filament-path][plan][hits][bypass]") {
    helix::test::ScopedGeometry micro(480, 272);
    constexpr int32_t kW = 285;
    constexpr int32_t kH = 151;
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, kW, kH);
    ui_filament_path_canvas_set_slot_count(w, 12);
    ui_filament_path_canvas_set_slot_width(w, 20);
    ui_filament_path_canvas_set_slot_overlap(w, 3);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::LINEAR));
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(kH, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_show_bypass(w, true);
    ui_filament_path_canvas_set_hub_callback(w, [](lv_point_t, void*) {}, nullptr);
    ui_filament_path_canvas_set_hub_actions(w, true);
    // A spool twice the lane size, its centre 10 px right of where it stands by default.
    const int32_t spool = helix::ui::ams_slot_spool_size() * 2;
    int32_t home_x = 0;
    int32_t home_y = 0;
    REQUIRE(helix::ui::filament_path_get_bypass_home(w, &home_x, &home_y));
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    helix::ui::filament_path_set_bypass_spot(w, home_x - c.x1 + 10, spool);
    render(*this, w);

    int32_t mx = 0;
    int32_t my = 0;
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(w, &mx, &my));
    CHECK(mx == home_x + 10);
    CHECK(my == home_y);
    // The default spot is still where a unit view starts from.
    int32_t again_x = 0;
    REQUIRE(helix::ui::filament_path_get_bypass_home(w, &again_x, nullptr));
    CHECK(again_x == home_x);

    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.hub_valid);
    const LinearHubFrame f = widget_frame(w);
    const int32_t spool_left = mx - spool / 2;
    const int32_t spool_bottom = my - helix::ui::bypass_spool_bottom_above_merge();
    const int32_t last_lane = c.x1 + get_slot_x(d, 11, c.x1);
    CAPTURE(spool_left, spool_bottom, last_lane, d->hits.hub.x2, f.hub_y);
    REQUIRE(spool_bottom - helix::ui::bypass_spool_box_size(spool) <= f.hub_y + f.hub_h / 2);
    // The bar ends at the larger spool's edge, or at the last lane's tube when that is further.
    CHECK(d->hits.hub.x2 <=
          std::max(spool_left, last_lane + static_cast<int32_t>(d->theme.tube_gauge)));
    // The bypass hit area follows the tube to the placed spot.
    REQUIRE(d->hits.bypass_valid);
    CHECK(d->hits.bypass.x1 + (d->hits.bypass.x2 - d->hits.bypass.x1) / 2 == mx);

    // Standing across the merge line, the tube runs into its card's left side.
    helix::ui::filament_path_set_bypass_spot(w, home_x - c.x1 + 10, spool, /*side_entry=*/true);
    render(*this, w);
    REQUIRE(d->hits.bypass_valid);
    CHECK(d->hits.bypass.x1 + (d->hits.bypass.x2 - d->hits.bypass.x1) / 2 ==
          mx - helix::ui::bypass_spool_box_size(spool) / 2);

    // Back at its default, it stands where it did.
    helix::ui::filament_path_set_bypass_spot(w, -1, 0);
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(w, &mx, nullptr));
    CHECK(mx == home_x);
}

namespace {

// The lowest point a band reading the active lane's filament stands at, or nothing when no band
// reads it. Every route here runs downward, spool to nozzle.
std::optional<float> furthest_reading_y(const PathPlan& plan) {
    std::optional<float> y;
    for (int i = 0; i < plan.band_count; i++)
        if (plan.bands[i].state == BandState::Active)
            y = std::max(y.value_or(plan.bands[i].at.y), plan.bands[i].at.y);
    return y;
}

} // namespace

TEST_CASE("FilamentPath plan: no tube fills past the furthest sensor reading filament",
          "[filament-path][plan][sensor_bound]") {
    struct Case {
        const char* name;
        std::unique_ptr<FilamentPathData> (*make)();
        PathPlan& (*plan)(const FilamentPathData&);
    };
    const Case cases[] = {
        {"HUB", [] { return make_data(helix::PathTopology::HUB); },
         [](const FilamentPathData& d) -> PathPlan& { return plan_for(d); }},
        {"LINEAR", [] { return make_data(helix::PathTopology::LINEAR); },
         [](const FilamentPathData& d) -> PathPlan& { return plan_for(d); }},
        {"PARALLEL", [] { return make_u1_data(); },
         [](const FilamentPathData& d) -> PathPlan& { return parallel_plan(d); }},
        {"MIXED", [] { return make_data(helix::PathTopology::MIXED); },
         [](const FilamentPathData& d) -> PathPlan& { return mixed_plan(d); }},
    };
    // NOZZLE is left out: its sensor is the nozzle's own, which no band draws.
    const PathSegment reached[] = {PathSegment::SPOOL, PathSegment::PREP,   PathSegment::LANE,
                                   PathSegment::HUB,   PathSegment::OUTPUT, PathSegment::TOOLHEAD};
    helix::test::SampleChecks samples;
    int bounded = 0;
    for (const Case& c : cases) {
        for (const PathSegment seg : reached) {
            auto d = c.make();
            load_active(*d, 1, seg);
            d->slot_filament_states[1] = {seg, kSlotColors[1]};
            const PathPlan& plan = c.plan(*d);
            const pg::FilamentPath filled = plan.active_route >= 0
                                                ? filled_prefix(plan.routes[plan.active_route])
                                                : pg::FilamentPath{};
            const std::optional<float> bound = furthest_reading_y(plan);
            bounded += bound.has_value();
            const bool within =
                filled.count == 0 ||
                // A band is drawn across its sensor's row: the hub's sits a thickness inside.
                (bound && seg_end(filled.segs[filled.count - 1]).y <= *bound + kHubSensorThickness);
            SAMPLE_CHECK(samples, within,
                         std::string(c.name) + " reached " + std::to_string(static_cast<int>(seg)));
        }
        // The rule stops at the sensor, not before it: a lane its toolhead sensor reads fills.
        auto d = c.make();
        load_active(*d, 1, PathSegment::TOOLHEAD);
        d->slot_filament_states[1] = {PathSegment::TOOLHEAD, kSlotColors[1]};
        const PathPlan& plan = c.plan(*d);
        REQUIRE(plan.active_route >= 0);
        SAMPLE_CHECK(samples, filled_prefix(plan.routes[plan.active_route]).count > 0,
                     std::string(c.name) + " at the toolhead");
    }
    samples.done(std::size(cases) * (std::size(reached) + 1));
    CHECK(bounded > 0);
}

TEST_CASE("FilamentPath plan: a strand faulted at the toolhead fills the run into the head",
          "[filament-path][plan][sensor_bound][toolhead_strand]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->toolhead_sensor_triggered = true;
    d->error_segment = static_cast<int>(PathSegment::TOOLHEAD);
    REQUIRE(d->active_slot < 0);
    // The run into the head: filled in the error color on the tube's own line, plain walls, no
    // sensor mark; nothing above it filled or marked.
    const auto check_fault_run = [&](const PathPlan& plan, float run_len) {
        REQUIRE(plan.trunk_route >= 0);
        const Route& t = plan.routes[plan.trunk_route];
        REQUIRE(t.path.count >= 2);
        const pg::PathSeg& run = t.path.segs[t.path.count - 1];
        const SpanStyle& st = t.style[t.path.count - 1];
        CHECK(st.filled);
        CHECK(st.wall == TubeWall::Plain);
        CHECK(lv_color_eq(st.bore, d->theme.color_error));
        CHECK(seg_start(run).x == Catch::Approx(200));
        CHECK(seg_end(run).x == Catch::Approx(200));
        CHECK(seg_end(run).y - seg_start(run).y == Catch::Approx(run_len));
        bool above = false;
        for (int i = 0; i + 1 < t.path.count; i++)
            above |= t.style[i].filled || t.style[i].wall == TubeWall::Error;
        CHECK_FALSE(above);
        bool head_mark = false;
        for (int i = 0; i < plan.band_count; i++)
            head_mark |= plan.bands[i].dot || near(plan.bands[i].at, 200, 272, 0.5f);
        CHECK_FALSE(head_mark);
    };
    SECTION("the toolhead band drawn on the tube") {
        check_fault_run(plan_for(*d), head_fault_run(*d));
        CHECK(band_at(plan_for(*d), 200, kHubOutputBandY)->state == BandState::Empty);
    }
    SECTION("the toolhead sensor drawn as the head's inlet dot") {
        d->view_hub_h = 24;
        // Under a view scale the head stands on the canvas foot, its top the frame's own: the run
        // starts no higher than the toolhead band in the clear room over the head.
        static PathPlan plan;
        const BaseGeometry g = geometry();
        const LinearHubFrame f = compute_linear_hub_frame(*d, g);
        plan_linear_hub(f, *d, g, plan);
        check_fault_run(plan, std::min(head_fault_run(*d), (float)(f.inlet_y - f.toolhead_y)));
    }
    SECTION("a hub reading the same strand shows it at its band too") {
        d->hub_sensor_triggered = true;
        CHECK(band_at(plan_for(*d), 200, kHubOutputBandY)->state == BandState::Error);
    }
    SECTION("the sensor no longer reading: no fault in the tube") {
        d->toolhead_sensor_triggered = false;
        const PathPlan& plan = plan_for(*d);
        const Route& t = plan.routes[plan.trunk_route];
        CHECK_FALSE(t.style[t.path.count - 1].filled);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: an eject streams on its own lane, the loaded lane keeps its route",
                 "[filament-path][plan][eject]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_active_slot(w, 0);
    ui_filament_path_canvas_set_filament_segment(w, static_cast<int>(PathSegment::NOZZLE));
    ui_filament_path_canvas_set_slot_filament(w, 0, static_cast<int>(PathSegment::NOZZLE),
                                              kSlotColors[0]);
    ui_filament_path_canvas_set_slot_filament(w, 2, static_cast<int>(PathSegment::LANE),
                                              kSlotColors[2]);
    render(*this, w);
    const FilamentPathData* d = get_data(w);
    const pg::FilamentPath loaded = d->path_cache.path;
    REQUIRE(loaded.count > 0);
    REQUIRE(d->path_cache.work_path.count == 0);

    ui_filament_path_canvas_set_working_slot(w, 2);
    render(*this, w);
    // The loaded lane's route is untouched, down to the nozzle.
    REQUIRE(d->path_cache.path.count == loaded.count);
    CHECK(near(seg_end(d->path_cache.path.segs[loaded.count - 1]),
               seg_end(loaded.segs[loaded.count - 1]).x, seg_end(loaded.segs[loaded.count - 1]).y));
    // The ejected lane streams on its own run: from its spool, ending above the hub, not on
    // the trunk.
    const pg::FilamentPath& work = d->path_cache.work_path;
    REQUIRE(work.count > 0);
    CHECK(seg_start(work.segs[0]).x == Catch::Approx(250).margin(1));
    CHECK(seg_end(work.segs[work.count - 1]).y < (float)widget_frame(w).hub_y);
    lv_obj_delete(w);
}

TEST_CASE("AmsSystemInfo: the path draws the seated slot while another one is worked",
          "[filament-path][eject]") {
    helix::AmsSystemInfo info;
    info.current_slot = 1;
    info.operation_working_slot = 3; // a lane being ejected, or a Snapmaker head mid-op
    CHECK(info.path_active_slot() == 1);
}
