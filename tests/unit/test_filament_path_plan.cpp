// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// LINEAR/HUB route plan for the filament_path_canvas detail panel.
//
// The [hits] cases render the widget and pin the hub/buffer/bypass hit rects
// the click handler reads, so the renderer records exactly the boxes it draws.
// The rest run the pure frame → plan step on a fixed 400x400 frame: slots at
// x = 50, 150, 250, 350, center 200; entry -48, prep 40, hub 120 (h 40, top
// 100), output 140, merge 232, toolhead 272, nozzle 348, head top 311, inlet 316.

#include "ui_ams_detail.h"
#include "ui_ams_lane_spool.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_fonts.h"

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
#include "core/noto_sans_fonts.h"
#include "filament_path_test_helpers.h"
#include "helix/ui/text_metrics.h"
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

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: HUB hit rects match the drawn boxes",
                 "[filament-path][plan][hits]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_buffer_info(w, true, 0);
    ui_filament_path_canvas_set_show_bypass(w, true);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    const int32_t r = d->theme.sensor_radius;
    const int32_t hw = d->theme.hub_width;
    const int32_t cx = c.x1 + 200;
    const int32_t hub_h = (int32_t)(H * kHubHeightRatio);
    // Only as wide as its label: the lanes all enter it at its center.
    const LinearHubFrame f = widget_frame(w);
    const int32_t hub_y = f.hub_y;
    const int32_t hub_w = f.hub_box_w;
    CHECK(hub_w == hw);
    REQUIRE(d->hits.hub_valid);
    CHECK(area_eq(d->hits.hub,
                  {cx - hub_w / 2, hub_y - hub_h / 2, cx + hub_w / 2, hub_y + hub_h / 2}));

    // The buffer's control, centered on the trunk under the hub.
    REQUIRE((f.has_buffer && d->hits.buffer_valid));
    CHECK(
        area_eq(d->hits.buffer, buffer_control_hit(cx, f.buffer_y, buffer_capsule_height(hub_h))));

    const int32_t bx = c.x1 + (int32_t)(W * kBypassXRatio);
    const int32_t my = f.bypass_merge_y;
    REQUIRE(d->hits.bypass_valid);
    CHECK(area_eq(d->hits.bypass, {bx - r * 3, my - r * 4, bx + r * 3, my + r * 4}));
    CHECK(d->hits.origin.x == c.x1);
    CHECK(d->hits.origin.y == c.y1);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: LINEAR selector hit rect spans the slot row",
                 "[filament-path][plan][hits]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::LINEAR));
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    const int32_t r = d->theme.sensor_radius;
    const int32_t cx = c.x1 + 200;
    const int32_t hub_h = (int32_t)(H * kHubHeightRatio);
    const int32_t sel_y = c.y1 + (int32_t)(H * kPrepYRatio) + r + hub_h / 2;
    const int32_t sel_w = 300 + LV_MAX(100, r * 4);

    REQUIRE(d->hits.hub_valid);
    CHECK(area_eq(d->hits.hub,
                  {cx - sel_w / 2, sel_y - hub_h / 2, cx + sel_w / 2, sel_y + hub_h / 2}));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a LINEAR selector bar and its gear end short of the bypass spool",
                 "[filament-path][plan][hits][bypass]") {
    // A 12-lane selector on a 480x272 screen's path: the bypass spool stands at the bar's
    // level, right of its last lane.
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
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    const LinearHubFrame f = widget_frame(w);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    int32_t mx = 0;
    int32_t my = 0;
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(w, &mx, &my));
    // The spool widget, where the panel stands it over the merge point.
    const int32_t box = helix::ui::bypass_spool_box_size();
    const int32_t spool_left = mx - helix::ui::ams_slot_spool_size() / 2;
    const int32_t spool_bottom = my - helix::ui::bypass_spool_bottom_above_merge();
    const int32_t last_lane = c.x1 + get_slot_x(d, 11, c.x1);
    CAPTURE(spool_left, spool_bottom, box, last_lane, f.hub_y, f.hub_h);
    // The case at hand: the spool stands at the bar's level, just right of the last lane.
    REQUIRE(spool_bottom - box <= f.hub_y + f.hub_h / 2);
    REQUIRE(last_lane < spool_left);

    REQUIRE(d->hits.hub_valid);
    CAPTURE(d->hits.hub.x1, d->hits.hub.x2);
    // The bar, gear included, ends before the spool and still takes the last lane's tube.
    CHECK(d->hits.hub.x2 <= spool_left);
    CHECK(d->hits.hub.x2 > last_lane);
    CHECK(d->hits.hub.x1 < c.x1 + get_slot_x(d, 0, c.x1));
    // The gear stands inside it, so the box the getter reports is the one tapped.
    lv_area_t hub;
    REQUIRE(ui_filament_path_canvas_get_hub_box(w, &hub));
    CHECK(area_eq(hub, d->hits.hub));
}

TEST_CASE("FilamentPath: a hub box its label and gear widen stays left of its limit",
          "[filament-path][plan][hits][bypass]") {
    // A 20 px box about x=100, its label 60 px and its gear 10 px wide.
    HubBoxExtras inside;
    inside.max_right = 120;
    const HubBoxShape in = hub_box_shape(100, 20, 60, 10, &inside);
    CHECK_FALSE(in.gear_outside);
    CHECK(in.width == 60 + 2 * (10 + 4));
    // It grows leftward: its right end stops at the limit.
    CHECK(in.cx + in.width / 2 == 120);

    // An outside gear is placed by the widened box: widened, the box would put it past 140.
    HubBoxExtras outside;
    outside.gear = GearPlace::BesideBox;
    outside.max_right = 140;
    const HubBoxShape out = hub_box_shape(100, 20, 60, 10, &outside);
    CHECK_FALSE(out.gear_outside);
    CHECK(out.cx + out.width / 2 <= 140);
    // With room for it, the gear stands outside and the box holds only the label.
    outside.max_right = 150;
    const HubBoxShape roomy = hub_box_shape(100, 20, 60, 10, &outside);
    CHECK(roomy.gear_outside);
    CHECK(roomy.cx == 100);
    CHECK(roomy.width == 60 + 2 * 4);
    // A box with no gear (no actions) still holds its label and slot.
    outside.slot_w = 12;
    const HubBoxShape plain = hub_box_shape(100, 20, 60, 0, &outside);
    CHECK(plain.width == 60 + 2 * 4 + 12);
    CHECK_FALSE(plain.gear_outside);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a short LINEAR selector bar widened for its label and gear stays "
                 "clear of the bypass spool",
                 "[filament-path][plan][hits][bypass]") {
    // Few lanes leave the bar narrower than its label and gear, which widen it toward the
    // spool beside it.
    helix::test::ScopedGeometry micro(480, 272);
    const int lanes = GENERATE(2, 3, 4, 6, 12);
    const int32_t width = GENERATE(160, 200, 240, 285);
    CAPTURE(lanes, width);
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, width, 151);
    ui_filament_path_canvas_set_slot_count(w, lanes);
    ui_filament_path_canvas_set_slot_width(w, 20);
    ui_filament_path_canvas_set_slot_overlap(w, 3);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::LINEAR));
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(151, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_show_bypass(w, true);
    ui_filament_path_canvas_set_hub_callback(w, [](lv_point_t, void*) {}, nullptr);
    ui_filament_path_canvas_set_hub_actions(w, true);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.hub_valid);
    int32_t mx = 0;
    int32_t my = 0;
    REQUIRE(ui_filament_path_canvas_get_bypass_merge_pos(w, &mx, &my));
    const LinearHubFrame f = widget_frame(w);
    const int32_t spool_left = mx - helix::ui::ams_slot_spool_size() / 2;
    const int32_t spool_bottom = my - helix::ui::bypass_spool_bottom_above_merge();
    const bool at_level = spool_bottom - helix::ui::bypass_spool_box_size() <= f.hub_y + f.hub_h &&
                          spool_bottom >= f.hub_y - f.hub_h;
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    // The bar always reaches the last lane's tube, past the spool's edge if it must.
    const int32_t limit =
        std::max(spool_left, c.x1 + get_slot_x(d, lanes - 1, c.x1) + d->theme.tube_gauge);
    CAPTURE(spool_left, limit, at_level, d->hits.hub.x1, d->hits.hub.x2);
    if (at_level)
        CHECK(d->hits.hub.x2 <= limit);
    // The getter reports the box drawn: the tap area less any gear outside it.
    lv_area_t hub;
    REQUIRE(ui_filament_path_canvas_get_hub_box(w, &hub));
    CHECK(hub.x1 == d->hits.hub.x1);
    CHECK(hub.y1 == d->hits.hub.y1);
    CHECK(hub.y2 == d->hits.hub.y2);
    CHECK(hub.x2 <= d->hits.hub.x2);
}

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

TEST_CASE("FilamentPath plan: the frame fixture lays out as the plan states",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    CHECK(f.entry_y == -48);
    CHECK(f.prep_y == 40);
    CHECK(f.hub_y == 120);
    CHECK(f.hub_h == 40);
    CHECK(f.output_y == 140);
    CHECK(f.bypass_merge_y == 232);
    CHECK(f.toolhead_y == 272);
    CHECK(f.nozzle_y == 348);
    CHECK(f.inlet_y == kInletY);
}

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

TEST_CASE("FilamentPath plan: band_segment crosses the tube", "[filament-path][plan]") {
    pg::PathPoint p0, p1;
    SensorBand b{{200, 140}, {0, 1}, BandState::Empty, kBg};
    band_segment(b, 5, p0, p1);
    CHECK(((near(p0, 194.5f, 140) && near(p1, 205.5f, 140)) ||
           (near(p1, 194.5f, 140) && near(p0, 205.5f, 140))));

    b.tangent = {1, 0};
    band_segment(b, 5, p0, p1);
    CHECK(((near(p0, 200, 134.5f) && near(p1, 200, 145.5f)) ||
           (near(p1, 200, 134.5f) && near(p0, 200, 145.5f))));

    // A mark inline on the trunk is no wider than its tube: the bar's ends and round caps span
    // the gauge exactly.
    b.kind = BandKind::Trunk;
    band_segment(b, 5, p0, p1);
    CHECK(std::fabs(p1.y - p0.y) + (float)kBandThickness == Catch::Approx(5.0f));
}

TEST_CASE("FilamentPath plan: the trunk's inline marks span the tube, a box edge's the box",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    const PathPlan& plan = plan_for(*d);
    int inline_marks = 0;
    for (int i = 0; i < plan.band_count; ++i) {
        const SensorBand& b = plan.bands[i];
        CAPTURE(i, b.at.x, b.at.y, b.on_box_edge);
        // The trunk runs down x 200 under the hub; its bypass merge and toolhead marks lie on it.
        const bool on_trunk = std::fabs(b.at.x - 200.0f) < 0.5f && b.at.y > (float)kHubOutputBandY;
        if (on_trunk) {
            CHECK(b.tube_wide());
            ++inline_marks;
        } else {
            CHECK_FALSE(b.tube_wide());
        }
    }
    CHECK(inline_marks >= 2);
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

TEST_CASE("FilamentPath plan: hub-edge bands are painted after the hub box",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    const PathPlan& plan = plan_for(*d);

    // paint_tubes paints the rest; render_linear_hub calls paint_box_bands
    // after draw_hub_section, so these clamp the tube over the box edge.
    for (int i = 0; i < 4; i++) {
        CHECK(band_at(plan, hub_entry_x(*d, i), 100) == nullptr);
        const SensorBand* load = band_at(plan, 50.0f + 100 * i, load_band_y(*d, i));
        REQUIRE(load != nullptr);
        CHECK_FALSE(load->on_box_edge);
    }
    const SensorBand* output = band_at(plan, 200, kHubOutputBandY);
    REQUIRE(output != nullptr);
    CHECK(output->on_box_edge);

    int on_edge = 0;
    for (int i = 0; i < plan.band_count; i++)
        on_edge += plan.bands[i].on_box_edge;
    CHECK(on_edge == 1);
    CHECK_FALSE(band_at(plan, 150, 40)->on_box_edge);
    CHECK_FALSE(band_at(plan, 200, 232)->on_box_edge);
    CHECK_FALSE(band_at(plan, 200, 272)->on_box_edge);
}

TEST_CASE("FilamentPath plan: the hub's sensor reads the same over a drawn unit or not",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    d->view_hub_h = 24;
    const auto hub_band = [&]() -> const SensorBand* {
        const PathPlan& plan = plan_for(*d);
        for (int i = 0; i < plan.band_count; i++)
            if (plan.bands[i].on_box_edge)
                return &plan.bands[i];
        return nullptr;
    };
    const SensorBand* plain = hub_band();
    REQUIRE(plain != nullptr);
    CHECK(plain->state == BandState::Active);
    d->art_sensors = true;
    const SensorBand* drawn = hub_band();
    REQUIRE(drawn != nullptr);
    CHECK(drawn->state == BandState::Active);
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

TEST_CASE("FilamentPath plan: under a drawn unit a prep-only lane's mark lies along its edge",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    d->view_hub_h = 24;
    d->art_sensors = true;
    d->art_draws_prep = false;
    for (int i = 0; i < 4; i++) {
        d->slot_has_prep_sensor[i] = true;
        d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::None;
        // The lanes start on the slanted edge, stepping down 20 px a lane.
        d->lane_entry_rise[i] = 20 * (3 - i);
        d->lane_band_drop[i] = 2;
    }
    BaseGeometry g = geometry();
    g.lane_entry_y = 60;
    static PathPlan plan;
    plan_linear_hub(compute_linear_hub_frame(*d, g, kGlyphTop), *d, g, plan);
    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        const SensorBand* mark = nullptr;
        for (int b = 0; b < plan.band_count; b++)
            if (std::fabs(plan.bands[b].at.x - (50.0f + 100 * i)) < 1.0f &&
                plan.bands[b].at.y < 70.0f)
                mark = &plan.bands[b];
        REQUIRE(mark != nullptr);
        // Tilted with the edge, not square across the tube.
        CHECK(std::fabs(mark->tangent.x) > 0.1f);
    }
    // The loaded lane's mark takes its filament's state.
    for (int b = 0; b < plan.band_count; b++)
        if (std::fabs(plan.bands[b].at.x - 150.0f) < 1.0f)
            CHECK(plan.bands[b].state != BandState::Empty);
}

TEST_CASE("FilamentPath plan: under a drawn selector the lanes run unbroken to the head's hub",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->hub_on_toolhead = true;
    load_active(*d, 1, PathSegment::NOZZLE);
    const auto hidden_spans = [&] {
        const PathPlan& plan = plan_for(*d);
        int hidden = 0;
        for (int i = 0; i < 4; ++i)
            for (int k = 0; k < plan.routes[i].path.count; ++k)
                hidden += !plan.routes[i].style[k].painted;
        return hidden;
    };
    // Without a drawing every lane passes hidden behind the drawn selector bar; with one, only
    // the loaded lane's pass through the head's hub box stays hidden.
    const int with_bar = hidden_spans();
    d->art_sensors = true;
    const int drawn = hidden_spans();
    CHECK(with_bar >= 4);
    CHECK(drawn <= 1);
}

TEST_CASE("FilamentPath plan: a lane at the hub fills only as far as a sensor reads it",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::HUB);

    SECTION("a hub with no sensor: the hub reading is the furthest, to the hub bottom") {
        d->has_hub_sensor = false;
        const Route& r = plan_for(*d).routes[1];
        const pg::FilamentPath filled = filled_prefix(r);
        REQUIRE(filled.count > 0);
        CHECK(near(seg_end(filled.segs[filled.count - 1]), 200, 140));
        for (int i = filled.count; i < r.path.count; i++) {
            CHECK(r.style[i].wall == TubeWall::Plain);
            CHECK_FALSE(r.style[i].filled);
        }
    }
    SECTION("a hub sensor that has not read it: to the load sensor") {
        const Route& r = plan_for(*d).routes[1];
        const pg::FilamentPath filled = filled_prefix(r);
        REQUIRE(filled.count > 0);
        CHECK(seg_end(filled.segs[filled.count - 1]).y == Catch::Approx(load_band_y(*d, 1)));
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

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath paint: the loaded lane's tube shows over the others on the bus",
                 "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 0, PathSegment::NOZZLE);
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    const PathPlan& plan = plan_for(*d);
    REQUIRE(plan.active_route == 0);
    // Lane 1 (x 150) joins lane 0's run on the bus on its way to the hub's left face.
    const float bus_y = f.hub_bus[0].pts[1].y;
    REQUIRE(f.hub_bus[1].pts[1].y == bus_y);
    REQUIRE(f.hub_bus[1].pts[2].x > 160.0f);
    const int32_t x = (int32_t)(150.0f + f.hub_bus[1].pts[2].x) / 2;

    lv_draw_buf_t* buf = lv_draw_buf_create(400, 400, LV_COLOR_FORMAT_ARGB8888, 0);
    REQUIRE(buf != nullptr);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    lv_canvas_fill_bg(canvas, kBg, LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    paint_tubes(&layer, plan, tube_palette(*d));
    lv_canvas_finish_layer(canvas, &layer);

    // Across the shared run the loaded lane's wall shows, never the idle lane's over it.
    const auto near_color = [](lv_color32_t px, lv_color_t c) {
        return std::abs(px.red - c.red) <= 6 && std::abs(px.green - c.green) <= 6 &&
               std::abs(px.blue - c.blue) <= 6;
    };
    int accent = 0, idle = 0;
    for (int32_t y = (int32_t)bus_y - 12; y <= (int32_t)bus_y + 12; y++) {
        const lv_color32_t px = lv_canvas_get_px(canvas, x, y);
        accent += near_color(px, d->theme.color_accent);
        idle += near_color(px, d->theme.color_idle);
    }
    CAPTURE(bus_y, accent, idle);
    CHECK(accent > 0);
    CHECK(idle == 0);
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}

namespace {

// Every lane route's points, sampled along it, at or below the ones before: nothing climbs.
// Only for level outlets, where no lane runs up a sloped bus.
bool routes_descend(const PathPlan& plan, int lanes) {
    for (int i = 0; i < lanes; ++i) {
        const pg::FilamentPath& p = plan.routes[i].path;
        const float len = pg::path_length(p);
        float last = -1e9f;
        for (int s = 0; s <= 400; ++s) {
            const float y = pg::path_point_at(p, len * (float)s / 400.0f).y;
            if (y < last - 0.05f)
                return false;
            last = std::max(last, y);
        }
    }
    return true;
}

} // namespace

// Every head shape: the hub's room under the bus ends at the head's top, which each shape puts
// at its own height.
TEST_CASE("FilamentPath plan: a short HUB canvas lowers its hub under the lanes' bus",
          "[filament-path][plan][bus]") {
    helix::test::SampleChecks samples;
    int styles = 0;
    for (int style = 0; style <= helix::kLastToolheadStyle; ++style) {
        const helix::test::ScopedToolheadStyle scoped(static_cast<helix::ToolheadStyle>(style));
        auto d = make_data(helix::PathTopology::HUB);
        load_active(*d, 0, PathSegment::NOZZLE);
        BaseGeometry g = geometry();
        g.height = kShortRatioCanvas;
        const int32_t glyph_top =
            toolhead_top_y(linear_hub_nozzle_y(*d, g), canvas_head_scale(*d, g));
        const LinearHubFrame f = compute_linear_hub_frame(*d, g, glyph_top);
        // Its ratio place (a quarter down) stands over the bus; the hub moves down onto it.
        pg::MergeLaneIn starts[4];
        for (int i = 0; i < 4; ++i)
            starts[i] = {f.hub_bus[i].pts[0].x, f.hub_bus[i].pts[0].y};
        const int32_t bus_top = (int32_t)std::ceil(hub_bus_top(*d, f, starts, 4));
        SAMPLE_REQUIRE(samples, bus_top > g.y_off + (int32_t)(g.height * 0.25f), style);
        SAMPLE_CHECK(samples, f.hub_y - f.hub_h / 2 == bus_top, style);
        SAMPLE_CHECK(samples, hub_bus_fits(*d, f), style);
        for (int i = 0; i < 4; ++i)
            SAMPLE_CHECK(samples,
                         f.hub_bus[i].pts[1].y - f.hub_bus[i].pts[0].y >=
                             hub_bus_min_drop(*d) - 0.5f,
                         style);
        static PathPlan plan;
        plan_linear_hub(f, *d, g, plan);
        SAMPLE_CHECK(samples, routes_descend(plan, 4), style);
        ++styles;
    }
    REQUIRE(styles == helix::kLastToolheadStyle + 1);
    samples.done(8 * (size_t)styles);
}

TEST_CASE("FilamentPath plan: a HUB canvas too short for its bus asks for the height it needs",
          "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    BaseGeometry g = geometry();
    g.height = kShortBusCanvas;
    const auto frame_at = [&](int32_t h) {
        BaseGeometry at = g;
        at.height = h;
        return compute_linear_hub_frame(
            *d, at, toolhead_top_y(linear_hub_nozzle_y(*d, at), canvas_head_scale(*d, at)));
    };
    // The tallest canvas whose hub stands over its bus: too short for the room under the hub.
    for (g.height = kShortBusCanvas; g.height > 30 && hub_bus_fits(*d, frame_at(g.height));)
        --g.height;
    CAPTURE(g.height);
    REQUIRE_FALSE(hub_bus_fits(*d, frame_at(g.height)));
    const int32_t need = linear_hub_required_height(*d, g);
    CAPTURE(need);
    CHECK(need > g.height);
    CHECK(hub_bus_fits(*d, frame_at(need)));
}

TEST_CASE("FilamentPath plan: a short MIXED canvas lowers its hub under the lanes' bus",
          "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::MIXED);
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;
    BaseGeometry g = geometry();
    // Short enough that the hub's ratio place (0.59 of the run down) stands over the bus.
    g.height = 170;
    const MixedFrame f = compute_mixed_frame(*d, g);
    REQUIRE(f.hub_count == 2);
    const int32_t run = f.toolhead_y - f.entry_y;
    CAPTURE(run, f.sensor_y, f.hub_cy, f.hub_h);
    for (int i = 2; i < 4; ++i) {
        CAPTURE(i);
        const pg::MergeLaneOut& lane = f.hub_bus[f.slot_to_bus[i]];
        // The full drop onto the bus, and the bus a leg over the hub.
        CHECK(lane.pts[1].y - lane.pts[0].y == Catch::Approx(18.0f));
        CHECK(lane.pts[2].y >= lane.pts[1].y);
        CHECK(lane.pts[3].y - lane.pts[2].y >= 12.0f - 0.5f);
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath paint: a strand stuck past the hub shows over the selected empty "
                 "lane on the bus",
                 "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    // Lane 1 is selected and empty; lane 0's strand reached past the hub.
    d->active_slot = 1;
    d->filament_segment = static_cast<int>(PathSegment::NONE);
    d->slot_filament_states[0].segment = PathSegment::OUTPUT;
    d->slot_filament_states[0].color = kSlotColors[0];
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    const PathPlan& plan = plan_for(*d);
    REQUIRE(plan.active_route == 1);
    const float bus_y = f.hub_bus[0].pts[1].y;
    REQUIRE(f.hub_bus[1].pts[1].y == bus_y);
    // On the run lanes 0 and 1 share, short of the hub's left face.
    REQUIRE(f.hub_bus[1].pts[2].x > 160.0f);
    const int32_t x = (int32_t)(150.0f + f.hub_bus[1].pts[2].x) / 2;

    lv_draw_buf_t* buf = lv_draw_buf_create(400, 400, LV_COLOR_FORMAT_ARGB8888, 0);
    REQUIRE(buf != nullptr);
    lv_obj_t* canvas = lv_canvas_create(test_screen());
    lv_canvas_set_draw_buf(canvas, buf);
    lv_canvas_fill_bg(canvas, kBg, LV_OPA_COVER);
    lv_layer_t layer;
    lv_canvas_init_layer(canvas, &layer);
    paint_tubes(&layer, plan, tube_palette(*d));
    lv_canvas_finish_layer(canvas, &layer);
    const lv_color_t strand = lv_color_hex(kSlotColors[0]);
    int shown = 0;
    for (int32_t y = (int32_t)bus_y - 3; y <= (int32_t)bus_y + 3; y++) {
        const lv_color32_t px = lv_canvas_get_px(canvas, x, y);
        shown += std::abs(px.red - strand.red) <= 6 && std::abs(px.green - strand.green) <= 6 &&
                 std::abs(px.blue - strand.blue) <= 6;
    }
    CHECK(shown > 0);
    lv_obj_delete(canvas);
    lv_draw_buf_destroy(buf);
}

TEST_CASE("FilamentPath: a lane's tip runs down its drop, along the slanted bus and into the hub",
          "[filament-path][plan][tip][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    const BaseGeometry g = slanted_bus(*d);
    load_active(*d, 3, PathSegment::PREP); // the prep sensor reads, the hub's does not
    const LinearHubFrame f = compute_linear_hub_frame(*d, g, kGlyphTop);
    // The bus slants down to the right with the edge, so lane 3 runs up it to the hub.
    REQUIRE(f.hub_bus[3].pts[1].y > f.hub_bus[0].pts[1].y);
    REQUIRE(f.hub_bus[3].pts[2].y < f.hub_bus[3].pts[1].y);
    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);
    REQUIRE(plan.active_route == 3);
    const TipRun run = tip_run(plan.routes[3], plan, 272.0f);
    REQUIRE(run.valid);
    // From the prep band under the edge to the hub's output sensor.
    CHECK(near(pg::path_point_at(run.path, run.fill_end), 350.0f, (float)lane_band_y(*d, f, 3),
               0.5f));
    CHECK(near(pg::path_point_at(run.path, run.next), 200.0f, kHubOutputBandY, 1.0f));
    CHECK_FALSE(run.next_is_head);

    d->path_cache.tip_valid = true;
    d->path_cache.tip_path = run.path;
    d->path_cache.tip_fill_end = run.fill_end;
    d->path_cache.tip_prev = run.prev;
    d->path_cache.tip_next = run.next;
    d->path_cache.tip_next_is_head = run.next_is_head;
    d->anim.flow_active = true;

    // Where the tip may stand: on the lane's own route down to the hub's face, then through the
    // hub box to its center and down.
    pg::FilamentPath lane_bus;
    pg::route_polyline_filleted(lane_bus, f.hub_bus[3].pts, 3, hub_bus_fillet(*d));
    pg::FilamentPath inside;
    const pg::PathPoint* hp = f.hub_bus[3].pts;
    inside.add_line(hp[2].x, hp[2].y, hp[3].x, hp[3].y);
    inside.add_line(hp[3].x, hp[3].y, (float)f.center_x, (float)f.output_y);
    const auto on_run = [&](pg::PathPoint p) { return on_path(lane_bus, p) || on_path(inside, p); };
    const float face_x = hp[2].x;
    const uint32_t times[] = {100u, 300u, 600u, 1500u, 4000u, 600000u};

    SECTION("a load: down the drop, left along the bus, into the hub, short of its sensor") {
        d->anim.operation = AnimDirection::LOADING;
        float last_tip = run.fill_end;
        float last_x = 350.0f;
        int on_bus = 0;
        for (uint32_t ms : times) {
            CAPTURE(ms);
            const auto t = operation_tip(*d, ms);
            REQUIRE(t);
            const pg::PathPoint p = pg::path_point_at(run.path, t->tip);
            CAPTURE(p.x, p.y);
            CHECK(t->tip > last_tip);
            CHECK(t->tip < run.next);
            CHECK(on_run(p));
            CHECK(p.x <= last_x + 0.01f);
            on_bus += p.x > face_x && p.x < 330.0f;
            last_tip = t->tip;
            last_x = p.x;
        }
        CHECK(on_bus >= 1);
    }
    SECTION("an unload: back out of the hub, right along the bus, up toward the prep band") {
        d->anim.operation = AnimDirection::UNLOADING;
        float last_tip = run.next;
        float last_x = 200.0f;
        for (uint32_t ms : times) {
            CAPTURE(ms);
            const auto t = operation_tip(*d, ms);
            REQUIRE(t);
            const pg::PathPoint p = pg::path_point_at(run.path, t->tip);
            CAPTURE(p.x, p.y);
            CHECK(t->tip < last_tip);
            CHECK(t->tip > run.fill_end);
            CHECK(on_run(p));
            CHECK(p.x >= last_x - 0.01f);
            last_tip = t->tip;
            last_x = p.x;
        }
    }
}

TEST_CASE("FilamentPath plan: an active bypass owns the trunk below the merge",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->buffer_present = true;
    d->bypass_active = true;
    d->active_slot = -1;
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
    for (int i = 0; i < b.path.count; i++) {
        CHECK(b.style[i].wall == TubeWall::Active);
        CHECK(lv_color_eq(b.style[i].bore, lv_color_hex(kBypassColor)));
    }
}

TEST_CASE("FilamentPath plan: under a hub on the head the bypass feeds the head directly",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->hub_on_toolhead = true;
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    // The direct feed joins the stub between the head's hub and the toolhead band.
    CHECK(f.bypass_merge_y > f.output_y);
    CHECK(f.bypass_merge_y < f.toolhead_y);
    const auto merge_y = static_cast<float>(f.bypass_merge_y);

    SECTION("engaged, the bypass owns the stub down to the head's inlet") {
        d->bypass_active = true;
        d->active_slot = -1;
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

TEST_CASE("FilamentPath plan: a staged lane stays visible in its own color",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    d->slot_filament_states[3] = {PathSegment::LANE, kSlotColors[3]};
    const PathPlan& plan = plan_for(*d);

    const Route& r = plan.routes[3];
    REQUIRE(r.path.count > 0);
    for (int i = 0; i < r.path.count; i++)
        CHECK(r.style[i].wall == TubeWall::Plain);
    // Filled down to the load sensor that reads it, never past it toward the hub.
    const pg::FilamentPath filled = filled_prefix(r);
    REQUIRE(filled.count > 0);
    REQUIRE(filled.count < r.path.count);
    CHECK(seg_end(filled.segs[filled.count - 1]).y == Catch::Approx(load_band_y(*d, 3)));
    CHECK(lv_color_eq(r.style[0].bore, lv_color_hex(kSlotColors[3])));
    // It ends where it meets the hub, on its right face.
    const LinearHubFrame f = compute_linear_hub_frame(*d, geometry(), kGlyphTop);
    const pg::PathPoint end = seg_end(r.path.segs[r.path.count - 1]);
    CHECK(near(end, f.hub_bus[3].pts[2].x, f.hub_bus[3].pts[2].y));

    const SensorBand* prep = band_at(plan, 350, 40);
    REQUIRE(prep != nullptr);
    CHECK(prep->state == BandState::Loaded);
    CHECK(lv_color_eq(prep->fill, lv_color_hex(kSlotColors[3])));
    // The load sensor reads it; no sensor sits at the hub entry.
    const SensorBand* load = band_at(plan, 350, load_band_y(*d, 3));
    REQUIRE(load != nullptr);
    CHECK(load->state == BandState::Loaded);
    CHECK(band_at(plan, end.x, end.y) == nullptr);
}

TEST_CASE("FilamentPath plan: fill and error follow the segment the filament reached",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);

    // Style of the first segment of the entry run (above prep) and of the bus
    // run (below prep) of slot 1's route.
    auto entry_style = [](const Route& r) { return r.style[0]; };
    auto bus_style = [](const Route& r) {
        for (int i = 0; i < r.path.count; i++)
            if (seg_start(r.path.segs[i]).y >= 40 - 0.01f)
                return r.style[i];
        return SpanStyle{};
    };
    const float load_y = load_band_y(*d, 1);

    SECTION("loaded to PREP: the entry run fills, the bus run stays empty") {
        load_active(*d, 1, PathSegment::PREP);
        const PathPlan& plan = plan_for(*d);
        const Route& r = plan.routes[1];
        CHECK(entry_style(r).wall == TubeWall::Active);
        CHECK(bus_style(r).wall == TubeWall::Plain);
        CHECK_FALSE(bus_style(r).filled);
        const SensorBand* load = band_at(plan, 150, load_y);
        REQUIRE(load != nullptr);
        CHECK(load->state == BandState::Empty);
    }
    SECTION("error at PREP with the lane loaded: only the prep band is an error") {
        load_active(*d, 1, PathSegment::LANE);
        d->error_segment = static_cast<int>(PathSegment::PREP);
        const PathPlan& plan = plan_for(*d);
        const Route& r = plan.routes[1];
        const SensorBand* prep = band_at(plan, 150, 40);
        REQUIRE(prep != nullptr);
        CHECK(prep->state == BandState::Error);
        CHECK(entry_style(r).wall == TubeWall::Active);
        CHECK(bus_style(r).wall == TubeWall::Active);
        for (int i = 0; i < r.path.count; i++)
            CHECK(r.style[i].wall != TubeWall::Error);
    }
    SECTION("error at LANE: only the bus run is an error") {
        load_active(*d, 1, PathSegment::LANE);
        d->error_segment = static_cast<int>(PathSegment::LANE);
        const PathPlan& plan = plan_for(*d);
        const Route& r = plan.routes[1];
        CHECK(entry_style(r).wall == TubeWall::Active);
        CHECK(bus_style(r).wall == TubeWall::Error);
    }
}

TEST_CASE("FilamentPath plan: the LINEAR selector passage runs hidden under the box",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::LINEAR);
    load_active(*d, 2, PathSegment::OUTPUT);
    const PathPlan& plan = plan_for(*d);

    REQUIRE(plan.active_route == 2);
    const Route& r = plan.routes[2];
    CHECK(contiguous(r.path));
    // Selector: top at prep + sensor_r = 44, bottom at 84, under slot 2.
    bool found = false;
    for (int i = 0; i < r.path.count; i++) {
        if (near(seg_start(r.path.segs[i]), 250, 44) && near(seg_end(r.path.segs[i]), 250, 84)) {
            found = true;
            // Hidden like a hub's: painted, it would cross the bar's label.
            CHECK_FALSE(r.style[i].painted);
        }
    }
    CHECK(found);
}

TEST_CASE("FilamentPath plan: the on-toolhead route fits the segment budget",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->hub_on_toolhead = true;
    d->show_bypass = false;
    load_active(*d, 0, PathSegment::NOZZLE);
    const PathPlan& plan = plan_for(*d);

    REQUIRE(plan.active_route == 0);
    const Route& r = plan.routes[0];
    CHECK(r.dropped == 0);
    CHECK(plan.dropped == 0);
    CHECK(contiguous(r.path));
    CHECK(near(seg_start(r.path.segs[0]), 50, -48));
    CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, kInletY));
}

TEST_CASE("FilamentPath plan: the toolhead band follows the unit's sensor, bypass or not",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->show_bypass = false;
    load_active(*d, 1, PathSegment::NOZZLE);

    // Stacked over the head: the toolhead band in the clear room over the art top (311).
    SECTION("a unit with a toolhead sensor gets a band on the trunk") {
        const PathPlan& plan = plan_for(*d);
        const SensorBand* b = band_at(plan, 200, 283);
        REQUIRE(b != nullptr);
        CHECK(b->state == BandState::Active);
        const Route& r = plan.routes[plan.active_route];
        CHECK(contiguous(r.path));
        CHECK(has_boundary(r.path, 200, 283));
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, kInletY));
    }
    SECTION("a unit without one gets none") {
        d->has_toolhead_sensor = false;
        const PathPlan& plan = plan_for(*d);
        CHECK(band_at(plan, 200, 283) == nullptr);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: the animation replays one unbroken active path",
                 "[filament-path][plan]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_active_slot(w, 1);
    ui_filament_path_canvas_set_filament_segment(w, static_cast<int>(PathSegment::NOZZLE));
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    const pg::FilamentPath& p = d->path_cache.path;
    REQUIRE(d->path_cache.valid);
    REQUIRE(p.count > 0);
    CHECK(contiguous(p));
    // From slot 1's spool entry to the top of the nozzle glyph.
    const int32_t nozzle_y = linear_hub_nozzle_y(*d, compute_base_geometry(w, d));
    CHECK(near(seg_start(p.segs[0]), (float)(c.x1 + 150),
               (float)(c.y1 + (int32_t)(H * kEntryYRatio))));
    CHECK(near(seg_end(p.segs[p.count - 1]), (float)(c.x1 + 200),
               (float)path_toolhead_inlet(nozzle_y, d->theme.extruder_scale).y));
}

TEST_CASE("FilamentPath plan: sixteen HUB lanes fit the segment and band budgets",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->slot_count = 16;
    for (int i = 0; i < 16; i++) {
        d->slot_has_prep_sensor[i] = true;
        d->slot_load_sensor[i] = helix::ui::LoadSensorPlace::LaneExit;
    }
    d->buffer_present = true;
    load_active(*d, 1, PathSegment::NOZZLE);
    BaseGeometry g;
    g.width = 800;
    g.height = 400;
    g.slot_count = 16;
    for (int i = 0; i < 16; i++)
        g.slot_x[i] = 25 + 50 * i;
    g.center_x = 400;
    static PathPlan plan;
    plan_linear_hub(compute_linear_hub_frame(*d, g, kGlyphTop), *d, g, plan);

    CHECK(plan.dropped == 0);
    for (int i = 0; i < plan.route_count; i++)
        CHECK(plan.routes[i].dropped == 0);
    // 16 prep + 16 load + output, merge, toolhead.
    CHECK(plan.band_count == 35);
    CHECK(contiguous(plan.routes[plan.active_route].path));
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

TEST_CASE("FilamentPath plan: a toolhead error under an active bypass marks the bypass route",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->bypass_active = true;
    d->active_slot = -1;
    d->error_segment = static_cast<int>(PathSegment::TOOLHEAD);
    const PathPlan& plan = plan_for(*d);

    const SensorBand* th = band_at(plan, 200, 272);
    REQUIRE(th != nullptr);
    CHECK(th->state == BandState::Error);

    REQUIRE(plan.bypass_route >= 0);
    const Route& b = plan.routes[plan.bypass_route];
    REQUIRE(b.path.count == 5);
    // Spool → merge (down, the turn, along), merge → toolhead, toolhead → inlet: the
    // TOOLHEAD run is the error, as on an AMS route; the run past the sensor stays filled.
    CHECK((b.style[2].wall == TubeWall::Active && b.style[4].wall == TubeWall::Active));
    CHECK((b.style[3].wall == TubeWall::Error && near(seg_end(b.path.segs[3]), 200, 272)));
    for (int i = 0; i < 5; i++)
        CHECK(b.style[i].filled);

    // The same input on an AMS lane styles its trunk the same way.
    auto ams = make_data(helix::PathTopology::HUB);
    load_active(*ams, 1, PathSegment::NOZZLE);
    ams->error_segment = static_cast<int>(PathSegment::TOOLHEAD);
    const PathPlan& ap = plan_for(*ams);
    const Route& a = ap.routes[ap.active_route];
    CHECK(a.style[a.path.count - 2].wall == TubeWall::Error);
    CHECK(a.style[a.path.count - 1].wall == TubeWall::Active);
}

TEST_CASE("FilamentPath plan: an idle trunk still shows an OUTPUT error", "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->active_slot = -1;
    d->error_segment = static_cast<int>(PathSegment::OUTPUT);
    const PathPlan& plan = plan_for(*d);

    CHECK(plan.active_route == -1);
    REQUIRE(plan.trunk_route >= 0);
    const SensorBand* out = band_at(plan, 200, kHubOutputBandY);
    REQUIRE(out != nullptr);
    CHECK(out->state == BandState::Error);
    const Route& t = plan.routes[plan.trunk_route];
    REQUIRE(t.path.count > 0);
    CHECK(t.style[0].wall == TubeWall::Error);
    CHECK_FALSE(t.style[0].filled);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: a narrow hub box grows to hold its gear",
                 "[filament-path][plan][hits]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_slot_count(w, 2);
    ui_filament_path_canvas_set_hub_callback(w, [](lv_point_t, void*) {}, nullptr);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    const int32_t hub_w = widget_frame(w).hub_box_w;
    const int32_t cx = c.x1 + 100;

    const lv_font_t* icon = theme_manager_get_font("icon_font_sm");
    REQUIRE(icon != nullptr);
    REQUIRE(d->theme.label_font != nullptr);
    lv_point_t gear, label;
    lv_text_get_size(&gear, ICON_SETTINGS, icon, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&label, "HUB", d->theme.label_font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    REQUIRE((hub_w - label.x) / 2 < gear.x + 4); // the frame's box is too narrow for it

    // The box drawn, and recorded, holds the centered label and the gear.
    const int32_t drawn_w = label.x + 2 * (gear.x + 4);
    REQUIRE(d->hits.hub_valid);
    CHECK(d->hits.hub.x1 == cx - drawn_w / 2);
    CHECK(d->hits.hub.x2 == cx + drawn_w / 2);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: on-toolhead records the selector as the hub hit",
                 "[filament-path][plan][hits]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_hub_on_toolhead(w, true);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    const int32_t r = d->theme.sensor_radius;
    const int32_t cx = c.x1 + 200;
    const int32_t hub_h = (int32_t)(H * kHubHeightRatio);
    const int32_t sel_y =
        c.y1 + (int32_t)(H * kPrepYRatio) + (int32_t)(H * (kHubHeightRatio / 2 + 0.02f));
    const int32_t sel_w = 300 + LV_MAX(100, r * 4);

    REQUIRE(d->hits.hub_valid);
    CHECK(area_eq(d->hits.hub,
                  {cx - sel_w / 2, sel_y - hub_h / 2, cx + sel_w / 2, sel_y + hub_h / 2}));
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

TEST_CASE("FilamentPath plan: once its strand leaves the hub, no lane stays drawn over the bus",
          "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 2, PathSegment::NOZZLE);
    REQUIRE(plan_for(*d).top_route >= 0);
    // Unloaded: the canvas replans into the same plan, and no strand reaches the hub now.
    d->filament_segment = static_cast<int>(PathSegment::NONE);
    d->active_slot = -1;
    CHECK(plan_for(*d).top_route == -1);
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
    bool lane_error_wall = false;
    for (int i = 0; i < plan.routes[3].path.count; i++)
        lane_error_wall |= plan.routes[3].style[i].wall == TubeWall::Error;
    CHECK(lane_error_wall);
    // Lane 2 has no filament: the error marks its spool run.
    CHECK(plan.routes[2].style[0].wall == TubeWall::Error);
    // The active route carries no error.
    const Route& active = plan.routes[plan.active_route];
    for (int i = 0; i < active.path.count; i++)
        CHECK(active.style[i].wall != TubeWall::Error);
}

TEST_CASE("FilamentPath: the system error belongs to the unit that owns it",
          "[filament-path][plan][lane_error]") {
    helix::AmsSystemInfo info;
    info.units.resize(2);
    info.units[0].slot_count = 4;
    info.units[0].first_slot_global_index = 0;
    info.units[1].slot_count = 2;
    info.units[1].first_slot_global_index = 4;
    for (int u = 0; u < 2; u++) {
        info.units[u].slots.resize(info.units[u].slot_count);
        for (int s = 0; s < info.units[u].slot_count; s++)
            info.units[u].slots[s].global_index = info.units[u].first_slot_global_index + s;
    }

    info.current_slot = 5;
    CHECK(helix::ui::ams_detail_error_in_view(info, 1));
    CHECK_FALSE(helix::ui::ams_detail_error_in_view(info, 0));
    CHECK(helix::ui::ams_detail_error_in_view(info, -1));

    info.current_slot = -1;
    CHECK_FALSE(helix::ui::ams_detail_error_in_view(info, 0));
    info.units[0].slots[2].error = helix::SlotError{"jam", helix::SlotError::ERROR};
    CHECK(helix::ui::ams_detail_error_in_view(info, 0));
    CHECK_FALSE(helix::ui::ams_detail_error_in_view(info, 1));
}

TEST_CASE(
    "FilamentPath: a strand fault shows on the unit whose hub reads it, a toolhead one on all",
    "[filament-path][plan][lane_error][hub_strand]") {
    helix::AmsSystemInfo info;
    info.units.resize(2);
    for (int u = 0; u < 2; u++) {
        info.units[u].slot_count = 4;
        info.units[u].first_slot_global_index = 4 * u;
        info.units[u].has_hub_sensor = true;
    }
    info.current_slot = -1;
    info.units[1].hub_sensor_triggered = true; // unit 1's hub holds the strand
    CHECK(helix::ui::ams_detail_error_in_view(info, 1, PathSegment::HUB));
    CHECK_FALSE(helix::ui::ams_detail_error_in_view(info, 0, PathSegment::HUB));
    CHECK(helix::ui::ams_detail_error_in_view(info, 0, PathSegment::TOOLHEAD));
    CHECK(helix::ui::ams_detail_error_in_view(info, 1, PathSegment::TOOLHEAD));
}

TEST_CASE_METHOD(XMLTestFixture, "FilamentPath: a lane of unknown color still reads as loaded",
                 "[filament-path][plan][lane_error]") {
    // The tube is filled, and its band's gray stands apart from the empty wall
    // in both themes.
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    d->slot_filament_states[3] = {PathSegment::LANE, helix::kAmsDefaultSlotColor};
    const PathPlan& plan = plan_for(*d);
    CHECK(plan.routes[3].style[0].filled);
    CHECK_FALSE(lv_color_eq(plan.routes[3].style[0].bore, kBg));
    CHECK_FALSE(plan.routes[2].style[0].filled);
    const SensorBand* load = band_at(plan, 350, load_band_y(*d, 3));
    REQUIRE(load != nullptr);
    CHECK(load->state == BandState::Loaded);

    const lv_color_t gray = lv_color_hex(helix::kAmsDefaultSlotColor);
    for (const char* wall : {"filament_idle_dark", "filament_idle_light"}) {
        CAPTURE(wall);
        const lv_color_t w = theme_manager_get_color(wall);
        const int dist = std::abs(w.red - gray.red) + std::abs(w.green - gray.green) +
                         std::abs(w.blue - gray.blue);
        CHECK(dist >= 60);
    }
}

TEST_CASE("FilamentPath geometry: split_path cuts a path where asked", "[filament-path][plan]") {
    pg::FilamentPath p;
    pg::route_orthogonal(p, 100, 0, 200, 100, 12.0f);
    const float total = pg::path_length(p);
    for (float frac : {0.0f, 0.3f, 0.5f, 0.8f, 1.0f}) {
        CAPTURE(frac);
        pg::FilamentPath head, tail;
        pg::split_path(p, total * frac, head, tail);
        CHECK(pg::path_length(head) == Catch::Approx(total * frac).margin(0.05));
        CHECK(pg::path_length(tail) == Catch::Approx(total * (1 - frac)).margin(0.05));
        if (head.count > 0 && tail.count > 0) {
            const pg::PathPoint a = seg_end(head.segs[head.count - 1]);
            CHECK(near(seg_start(tail.segs[0]), a.x, a.y, 0.05f));
        }
    }
}

TEST_CASE("FilamentPath plan: a measured bowden position never moves the static fill",
          "[filament-path][plan][bowden][sensor_bound]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::OUTPUT);

    // The hub bottom (200, 140): the hub sensor is the furthest that reads.
    auto filled_end_y = [&](int fill) {
        d->bowden_fill = fill;
        const PathPlan& plan = plan_for(*d);
        const Route& r = plan.routes[plan.active_route];
        CHECK(contiguous(r.path));
        const pg::FilamentPath f = filled_prefix(r);
        REQUIRE(f.count > 0);
        return seg_end(f.segs[f.count - 1]).y;
    };
    CHECK(filled_end_y(-1) == Catch::Approx(140).margin(0.5));
    CHECK(filled_end_y(25) == Catch::Approx(140).margin(0.5));
    CHECK(filled_end_y(100) == Catch::Approx(140).margin(0.5));
    // A running operation and its moving tip leave it as it is too.
    d->anim.operation = AnimDirection::LOADING;
    d->anim.flow_active = true;
    CHECK(filled_end_y(50) == Catch::Approx(140).margin(0.5));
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

TEST_CASE("FilamentPath: the bowden run ends at the toolhead sensor in either head view",
          "[filament-path][plan][tip]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::OUTPUT);
    SECTION("the sensor drawn as a band on the tube") {
        const PathPlan& plan = plan_for(*d);
        CHECK(tip_run(plan.routes[plan.active_route], plan, 272.0f).next_is_head);
    }
    SECTION("the sensor drawn as the head's inlet dot") {
        d->view_hub_h = 24;
        const PathPlan& plan = plan_for(*d);
        CHECK(tip_run(plan.routes[plan.active_route], plan, 272.0f).next_is_head);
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

TEST_CASE("FilamentPath plan: the lanes enter at the spool box's front edge",
          "[filament-path][plan][lane_entry]") {
    auto d = make_data(helix::PathTopology::HUB);
    load_active(*d, 1, PathSegment::NOZZLE);
    BaseGeometry g = geometry();
    g.lane_entry_y = -20; // the box front, above the canvas top
    const LinearHubFrame f = compute_linear_hub_frame(*d, g, kGlyphTop);
    REQUIRE(f.prep_on_box_edge);
    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);

    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        const Route& r = plan.routes[i];
        // The tube starts at the box edge, and the prep band clamps that edge
        // after the box is drawn.
        CHECK(near(seg_start(r.path.segs[0]), 50.0f + 100 * i, -20));
        CHECK(contiguous(r.path));
        const SensorBand* prep = band_at(plan, 50.0f + 100 * i, -20);
        REQUIRE(prep != nullptr);
        CHECK(prep->on_box_edge);
        // The load band stays on the lane's drop to the bus, midway down it, clear of the prep
        // band by two tube gauges.
        const float load_y = (f.hub_bus[i].pts[0].y + f.hub_bus[i].pts[1].y) / 2;
        CHECK(load_y - (-20) >= 2 * d->theme.tube_gauge);
        const SensorBand* load = band_at(plan, 50.0f + 100 * i, load_y);
        REQUIRE(load != nullptr);
        CHECK_FALSE(load->on_box_edge);
    }
}

TEST_CASE("FilamentPath plan: lanes start on a slanted box edge, their bands parallel to it",
          "[filament-path][plan][lane_entry]") {
    auto d = make_data(helix::PathTopology::HUB);
    // The edge rises 6 px a lane to the left; every band stands 12 px under its lane's start.
    for (int i = 0; i < 4; i++) {
        d->lane_entry_rise[i] = 6 * (3 - i);
        d->lane_band_drop[i] = 12;
    }
    BaseGeometry g = geometry();
    g.lane_entry_y = -20; // the lowest point of the edge, at the last lane
    const LinearHubFrame f = compute_linear_hub_frame(*d, g, kGlyphTop);
    REQUIRE(f.prep_on_box_edge);
    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);
    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        const Route& r = plan.routes[i];
        const float start = -20.0f - 6 * (3 - i);
        CHECK(lane_start_y(*d, f, i) == (int32_t)start);
        CHECK(near(seg_start(r.path.segs[0]), 50.0f + 100 * i, start));
        CHECK(contiguous(r.path));
        CHECK(lane_band_y(*d, f, i) == (int32_t)start + 12);
        const SensorBand* band = band_at(plan, 50.0f + 100 * i, start + 12);
        REQUIRE(band != nullptr);
        CHECK_FALSE(band->on_box_edge);
    }
    // A band never runs past its lane's row: held a band's width above it.
    d->lane_band_drop[3] = 500;
    CHECK(lane_band_y(*d, f, 3) == f.prep_y - kBandThickness);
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

TEST_CASE("FilamentPath plan: idle PARALLEL tools are one stroke each through their sensor",
          "[filament-path][plan][parallel]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    const PathPlan& plan = parallel_plan(*d);

    REQUIRE(plan.route_count == 4);
    CHECK(plan.active_route == -1);
    // Three quarters of the way from the lanes' entry (-48) to the heads' row (275).
    const float sensor_y = 194;
    const ParallelRows rows = parallel_rows(*d, geometry());
    const float inlet = (float)path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).y;
    for (int i = 0; i < 4; i++) {
        const Route& r = plan.routes[i];
        Stroke strokes[16];
        CHECK(coalesce(r, strokes, 16) == 1);
        CHECK(near(seg_start(r.path.segs[0]), 50.0f + 100 * i, -48));
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 50.0f + 100 * i, inlet));
        CHECK(has_boundary(r.path, 50.0f + 100 * i, sensor_y));
    }
    REQUIRE(plan.band_count == 4);
    for (int i = 0; i < 4; i++) {
        const SensorBand* b = head_dot_at(plan, 50.0f + 100 * i);
        REQUIRE(b != nullptr);
        CHECK(b->at.y == Catch::Approx(inlet));
        CHECK(b->state == BandState::Empty);
    }
}

TEST_CASE("FilamentPath plan: under a drawn unit a PARALLEL lane's mark stands for its load "
          "sensor only where that sensor stands at the lane's exit",
          "[filament-path][plan][parallel]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    d->art_sensors = true;
    d->art_draws_prep = false;
    using helix::ui::LoadSensorPlace;
    // Lane 0's load sensor at the lane's exit; lane 1's at the hub's inlet; neither has a
    // prep sensor the art would leave to the tube.
    d->slot_load_sensor[0] = LoadSensorPlace::LaneExit;
    d->slot_load_sensor[1] = LoadSensorPlace::HubInlet;
    for (int i = 0; i < 4; i++)
        d->slot_has_prep_sensor[i] = false;
    BaseGeometry g = geometry();
    g.lane_entry_y = 60;
    static PathPlan plan;
    plan_parallel(*d, g, plan);
    const auto marks_at = [&](float x) {
        int marks = 0;
        for (int b = 0; b < plan.band_count; b++)
            marks += std::fabs(plan.bands[b].at.x - x) < 1.0f && !plan.bands[b].dot;
        return marks;
    };
    CHECK(marks_at(50.0f) == 1);
    // Staged at the hub, it marks nothing where the lane leaves the unit.
    CHECK(marks_at(150.0f) == 0);
}

TEST_CASE("FilamentPath plan: PARALLEL tubes hang from below their spools",
          "[filament-path][plan][parallel][lane_entry]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    BaseGeometry g = geometry();
    g.lane_entry_y = -20; // the spools' flange bottom, above the canvas top
    static PathPlan plan;
    plan_parallel(*d, g, plan);

    // The round cap's top touches the flange bottom, never above it; the
    // sensor stays three quarters of the way down to the toolhead.
    const int32_t entry_y = -20 + (d->theme.tube_gauge + 1) / 2;
    const ParallelRows rows = parallel_rows(*d, g);
    CHECK(rows.entry_y == entry_y);
    CHECK(rows.sensor_y == entry_y + (int32_t)((275 - entry_y) * kParallelSensorFraction));
    REQUIRE(plan.route_count == 4);
    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        const Route& r = plan.routes[i];
        CHECK(near(seg_start(r.path.segs[0]), 50.0f + 100 * i, (float)entry_y));
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 50.0f + 100 * i,
                   (float)path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).y));
        CHECK(head_dot_at(plan, 50.0f + 100 * i) != nullptr);
    }

    // An edge too low to leave room above the sensor is ignored.
    g.lane_entry_y = 190;
    CHECK(parallel_rows(*d, g).entry_y == -48);
}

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

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a PARALLEL lane's entry reading is not raised to LANE",
                 "[filament-path][plan][parallel]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::PARALLEL));
    ui_filament_path_canvas_set_slot_prep_sensor(w, 1, true);
    ui_filament_path_canvas_set_active_slot(w, 1);
    ui_filament_path_canvas_set_filament_segment(w, static_cast<int>(PathSegment::PREP));
    CHECK(get_data(w)->filament_segment == static_cast<int>(PathSegment::PREP));
}

TEST_CASE("FilamentPath plan: a PARALLEL unit without a toolhead sensor draws no band there",
          "[filament-path][plan][parallel]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    d->has_toolhead_sensor = false;
    load_active(*d, 1, PathSegment::NOZZLE);
    const PathPlan& plan = parallel_plan(*d);
    CHECK(plan.band_count == 0);
    // The tube still runs unbroken from its spool to its head.
    const ParallelRows rows = parallel_rows(*d, geometry());
    for (int i = 0; i < 4; i++) {
        CAPTURE(i);
        const Route& r = plan.routes[i];
        CHECK(contiguous(r.path));
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 50.0f + 100 * i,
                   (float)path_toolhead_inlet(rows.toolhead_y, rows.tool_scale).y));
    }
}

TEST_CASE("FilamentPath plan: a short PARALLEL run keeps its two bands apart",
          "[filament-path][plan][parallel][lane_entry]") {
    auto d = make_u1_data();
    BaseGeometry g = geometry();
    g.height = 60;
    const ParallelRows rows = parallel_rows(*d, g);
    const int32_t gauge = d->theme.tube_gauge;
    CAPTURE(rows.entry_y, rows.prep_y, rows.sensor_y);
    // Short enough that three gauges below the cap would crowd the sensor.
    REQUIRE(rows.sensor_y - rows.entry_y < 3 * gauge + 2 * gauge + kBandThickness);
    REQUIRE(rows.sensor_y - rows.entry_y >= 2 * gauge + kBandThickness);
    CHECK(rows.sensor_y - rows.prep_y >= 2 * gauge + kBandThickness);
    CHECK(rows.prep_y >= rows.entry_y);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a PARALLEL lane with a load sensor still retracts to LANE",
                 "[filament-path][plan][parallel]") {
    // AFC's PARALLEL units: prep and load sensors on every lane.
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::PARALLEL));
    ui_filament_path_canvas_set_slot_prep_sensor(w, 1, true);
    ui_filament_path_canvas_set_slot_load_sensor(w, 1, helix::ui::LoadSensorPlace::LaneExit);
    ui_filament_path_canvas_set_active_slot(w, 1);
    ui_filament_path_canvas_set_filament_segment(w, static_cast<int>(PathSegment::PREP));
    CHECK(get_data(w)->filament_segment == static_cast<int>(PathSegment::LANE));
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

TEST_CASE("FilamentPath plan: MIXED heads, direct and shared, spread where they would touch",
          "[filament-path][plan][parallel]") {
    auto d = make_data(helix::PathTopology::MIXED);
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;
    BaseGeometry g = geometry();
    for (int i = 0; i < 4; ++i)
        g.slot_x[i] = 180 + 12 * i;
    const MixedFrame f = compute_mixed_frame(*d, g);
    const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, 0, f.tool_scale);
    const int32_t head_w = b.right - b.left;
    int32_t xs[3] = {f.head_x[0], f.head_x[1], f.hub_cx};
    std::sort(xs, xs + 3);
    for (int j = 1; j < 3; ++j)
        CHECK(xs[j] - xs[j - 1] > head_w);
}

TEST_CASE("FilamentPath plan: under a view scale a MIXED hub stands where its lanes meet, off "
          "the direct lanes, and the heads keep the lanes' order",
          "[filament-path][plan][parallel][art-fit]") {
    // A pass-through unit whose four outlets stand close together, as an HTLF's do.
    static const helix::ui::tray::RailFaceArt kArt{4,         1.69235f, 0.44159f, 0.10514f,
                                                   -0.00212f, 0.44159f, 0.99392f};
    auto d = make_data(helix::PathTopology::MIXED);
    d->view_hub_h = 24;
    d->rail_art = &kArt;
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;
    BaseGeometry g = geometry();
    g.height = per_lane_required_height(*d, g);
    const MixedFrame f = compute_mixed_frame(*d, g);
    REQUIRE(f.through.w > 0);
    REQUIRE(f.hub_count == 2);
    int32_t out[4];
    for (int i = 0; i < 4; ++i)
        out[i] = rail_outlet_x(kArt, f.through, i);
    // Heads in the lanes' order: no tube crosses another.
    CHECK(f.head_x[0] < f.head_x[1]);
    CHECK(f.head_x[1] < f.shared_head_x);
    // The hub stands clear of the direct lanes' outlets, between its own lanes and its head.
    CHECK(f.hub_cx - f.hub_w / 2 > out[1]);
    const int32_t meet = (out[2] + out[3]) / 2;
    CHECK(f.hub_cx < f.shared_head_x);
    CHECK(std::abs(f.hub_cx - meet) < std::abs(f.shared_head_x - meet));
}

TEST_CASE("FilamentPath plan: under a view scale per-lane heads stand at the canvas foot",
          "[filament-path][plan][parallel][art-fit]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    d->view_hub_h = 24;
    d->theme.tool_tag_h = 14;
    const BaseGeometry g = geometry();
    const ParallelRows r = parallel_rows(*d, g);
    const int32_t foot = toolhead_glyph_bounds(0, r.toolhead_y, r.tool_scale).bottom;
    // Only the tool tags' overhang below them, and no idle band.
    CHECK(foot + d->theme.tool_tag_h / 2 <= g.y_off + g.height);
    CHECK(foot + d->theme.tool_tag_h / 2 >= g.y_off + g.height - 6);
}

TEST_CASE("FilamentPath plan: on a compact view per-lane runs and heads shrink with its unit",
          "[filament-path][plan][parallel][art-fit]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    // A compact view: the hub stands as tall as its label, far more than its 2.3 units.
    d->view_hub_h = 17;
    d->view_unit = 5.0f;
    d->theme.extruder_scale = 12;
    BaseGeometry g = geometry();
    for (int i = 0; i < 4; ++i)
        g.slot_x[i] = 140 + 40 * i; // heads stand right under their lanes
    g.height = per_lane_required_height(*d, g);
    const ParallelRows r = parallel_rows(*d, g);
    const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, r.toolhead_y, r.tool_scale);
    CHECK(b.bottom - b.top <= kHeadUnits * d->view_unit);
    CHECK(b.top - r.entry_y <= 6.0f * d->view_unit + 2);
}

TEST_CASE("FilamentPath plan: under a view scale a row of heads on packed lanes takes at most "
          "half the width",
          "[filament-path][plan][parallel][art-fit]") {
    auto d = make_data(helix::PathTopology::PARALLEL);
    d->view_hub_h = 24;
    d->view_unit = 20.0f; // a roomy view: the heads' height sets no limit here
    BaseGeometry g = geometry();
    // Lanes closer than a head is wide: the heads spread and cannot grow into their pitch.
    for (int i = 0; i < 4; ++i)
        g.slot_x[i] = 120 + 12 * i;
    const auto row_w = [&](int32_t scale) {
        const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, 0, scale);
        return 4 * ((b.right - b.left) + 4 * d->theme.sensor_radius);
    };
    // Room for four heads at the hub layout's size: they keep it.
    g.width = 2 * row_w(d->theme.extruder_scale);
    CHECK(parallel_rows(*d, g).tool_scale == d->theme.extruder_scale);
    // A narrow canvas: they shrink to fit half of it.
    g.width = row_w(d->theme.extruder_scale) * 3 / 2;
    const int32_t scale = parallel_rows(*d, g).tool_scale;
    CHECK(scale < d->theme.extruder_scale);
    CHECK(row_w(scale) <= g.width / 2);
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

TEST_CASE("FilamentPath plan: a tool changer's heads grow into their lanes' pitch, each still "
          "under its own lane",
          "[filament-path][plan][parallel][art-fit]") {
    ToolRow t(6, 59, 261);
    const ParallelRows r = parallel_rows(*t.d, t.g);
    // Wider than six heads in half the canvas: the row stands under its lanes, not beside them.
    CHECK(6 * t.step(r.tool_scale) > t.g.width / 2);
    // No wider than the pitch: one more step would crowd a neighbor.
    CHECK(t.step(r.tool_scale) <= 59);
    CHECK(t.step(r.tool_scale + 1) > 59);
    for (int i = 0; i < 6; ++i) {
        CAPTURE(i);
        CHECK(parallel_head_x(*t.d, t.g, r, i) == t.g.slot_x[i]);
    }
}

TEST_CASE("FilamentPath plan: a tool changer's heads grow no taller than the room over their "
          "lanes' least run",
          "[filament-path][plan][parallel][art-fit]") {
    // Lanes far apart: only the height bounds the heads. They hang from the canvas top, or
    // from a spool edge well down it.
    ToolRow t(2, 200, 261);
    const bool edge = GENERATE(false, true);
    CAPTURE(edge);
    if (edge)
        t.g.lane_entry_y = 40;
    t.g.height = per_lane_required_height(*t.d, t.g) + 12;
    const ParallelRows r = parallel_rows(*t.d, t.g);
    if (edge)
        REQUIRE(r.entry_y > t.g.lane_entry_y);
    const helix::ui::GlyphBounds b = toolhead_glyph_bounds(0, r.toolhead_y, r.tool_scale);
    const float least_run = 9.2f * t.d->view_unit;
    CHECK((float)(b.top - r.entry_y) >= least_run);
    CHECK(r.sensor_y <= path_toolhead_inlet(r.toolhead_y, r.tool_scale).y);
}

TEST_CASE("FilamentPath plan: a tool changer's grown heads keep the lanes' sensor row above "
          "their inlets",
          "[filament-path][plan][parallel][art-fit]") {
    // Lanes far apart, so only the height bounds the heads, at every height from the least up,
    // hanging from the canvas top or from a spool edge.
    ToolRow t(4, 100, 261);
    const bool edge = GENERATE(false, true);
    CAPTURE(edge);
    if (edge)
        t.g.lane_entry_y = 40;
    const int32_t least = per_lane_required_height(*t.d, t.g);
    bool grew = false;
    for (int32_t h = least; h <= least + 300; h += 6) {
        CAPTURE(h);
        t.g.height = h;
        const ParallelRows r = parallel_rows(*t.d, t.g);
        grew |= r.tool_scale > t.d->theme.extruder_scale;
        CHECK(r.sensor_y <= path_toolhead_inlet(r.toolhead_y, r.tool_scale).y);
    }
    CHECK(grew);
}

TEST_CASE("FilamentPath plan: a tool changer's heads grow to at most 1.6 times the view's head",
          "[filament-path][plan][parallel][art-fit]") {
    // Lanes far apart over a tall canvas: nothing but the cap bounds them.
    ToolRow t(2, 200, 900);
    CHECK(parallel_rows(*t.d, t.g).tool_scale == 16);
}

TEST_CASE("FilamentPath plan: a tool changer's outer heads, tags included, grow only while they "
          "stay on their lanes",
          "[filament-path][plan][parallel][art-fit]") {
    // Wide lanes with the outer ones near the canvas edges: a larger head would step in from
    // the edge and bend its tube.
    ToolRow t(3, 70, 400);
    t.g.slot_x[0] = 18;
    t.g.slot_x[1] = 88;
    t.g.slot_x[2] = 158;
    t.g.width = 190;
    const ParallelRows r = parallel_rows(*t.d, t.g);
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        CHECK(parallel_head_x(*t.d, t.g, r, i) == t.g.slot_x[i]);
    }
}

TEST_CASE("FilamentPath plan: under a view scale a MIXED hub's lanes reach it over a bus, "
          "even when the hub stands off to one side",
          "[filament-path][plan][parallel][art-fit][bus]") {
    auto d = make_data(helix::PathTopology::MIXED);
    d->view_hub_h = 24;
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;
    BaseGeometry g = geometry();
    // Lanes packed close: the heads spread, carrying the hub off to one side of its lanes.
    for (int i = 0; i < 4; ++i)
        g.slot_x[i] = 180 + 12 * i;
    g.height = per_lane_required_height(*d, g);
    const MixedFrame f = compute_mixed_frame(*d, g);
    REQUIRE(f.hub_count == 2);
    REQUIRE(f.hub_cx != g.slot_x[2]);
    REQUIRE(f.hub_cx != g.slot_x[3]);
    const float bus_y = f.hub_bus[f.slot_to_bus[2]].pts[1].y;
    for (int i = 2; i < 4; ++i) {
        CAPTURE(i);
        const auto& lane = f.hub_bus[f.slot_to_bus[i]];
        // Down from its column, level along the bus and down into the hub's center.
        CHECK(lane.pts[1].x == lane.pts[0].x);
        CHECK(lane.pts[1].y == bus_y);
        CHECK(lane.pts[2].y == bus_y);
        CHECK(lane.pts[2].x == (float)f.hub_cx);
        CHECK(lane.pts[3].x == (float)f.hub_cx);
        CHECK(lane.pts[3].y - lane.pts[2].y >= kScaledFillet);
    }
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

namespace {

// No stroke of the route is filled or lit, and no wall glows.
void check_route_empty(const Route& r) {
    REQUIRE(r.path.count > 0);
    for (int i = 0; i < r.path.count; i++) {
        CHECK_FALSE(r.style[i].filled);
        CHECK(r.style[i].wall == TubeWall::Plain);
    }
}

} // namespace

TEST_CASE("FilamentPath plan: the active lane's empty tube does not glow",
          "[filament-path][plan][empty-lane]") {
    // The active filament segment reads SPOOL (nothing past the spool) while
    // the active slot's own report says it holds no filament.
    SECTION("PARALLEL: the mounted tool's lane is empty") {
        auto d = make_data(helix::PathTopology::PARALLEL);
        load_active(*d, 0, PathSegment::SPOOL);
        const PathPlan& plan = parallel_plan(*d);
        CHECK(plan.active_route == 0);
        check_route_empty(plan.routes[0]);
        const SensorBand* b = head_dot_at(plan, 50);
        REQUIRE(b != nullptr);
        CHECK(b->state == BandState::Empty);
    }
    SECTION("MIXED: the mounted direct lane is empty") {
        auto d = make_data(helix::PathTopology::MIXED);
        d->slot_is_hub_routed[2] = true;
        d->slot_is_hub_routed[3] = true;
        load_active(*d, 0, PathSegment::SPOOL);
        check_route_empty(mixed_plan(*d).routes[0]);
    }
    SECTION("HUB: the active lane is empty") {
        auto d = make_data(helix::PathTopology::HUB);
        load_active(*d, 1, PathSegment::SPOOL);
        check_route_empty(plan_for(*d).routes[1]);
    }
    SECTION("LINEAR: the selected gate is empty") {
        auto d = make_data(helix::PathTopology::LINEAR);
        load_active(*d, 2, PathSegment::SPOOL);
        check_route_empty(plan_for(*d).routes[2]);
    }
}

TEST_CASE("FilamentPath plan: filament at the active spool that no sensor reads fills nothing",
          "[filament-path][plan][empty-lane]") {
    SECTION("PARALLEL") {
        auto d = make_data(helix::PathTopology::PARALLEL);
        load_active(*d, 0, PathSegment::SPOOL);
        d->slot_filament_states[0] = {PathSegment::SPOOL, kSlotColors[0]};
        CHECK(filled_prefix(parallel_plan(*d).routes[0]).count == 0);
    }
    SECTION("HUB") {
        auto d = make_data(helix::PathTopology::HUB);
        load_active(*d, 1, PathSegment::SPOOL);
        d->slot_filament_states[1] = {PathSegment::SPOOL, kSlotColors[1]};
        CHECK(filled_prefix(plan_for(*d).routes[1]).count == 0);
    }
    SECTION("a strand in the path counts even before the slot reports it") {
        auto d = make_data(helix::PathTopology::PARALLEL);
        load_active(*d, 0, PathSegment::TOOLHEAD);
        CHECK(parallel_plan(*d).routes[0].style[0].filled);
    }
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

TEST_CASE("FilamentPath plan: a MIXED direct lane short of the nozzle fills to its sensor",
          "[filament-path][plan][mixed]") {
    auto d = make_data(helix::PathTopology::MIXED);
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;
    d->slot_filament_states[0] = {PathSegment::TOOLHEAD, kSlotColors[0]};
    const PathPlan& plan = mixed_plan(*d);

    const Route& r = plan.routes[0];
    REQUIRE(r.path.count == 2);
    CHECK(r.style[0].filled);
    CHECK_FALSE(r.style[1].filled);
    CHECK(near(seg_end(r.path.segs[1]), 50, mixed_inlet_y(*d)));
}

TEST_CASE("FilamentPath plan: PARALLEL and MIXED show an error on the mounted lane",
          "[filament-path][plan]") {
    SECTION("PARALLEL") {
        auto d = make_data(helix::PathTopology::PARALLEL);
        load_active(*d, 1, PathSegment::NOZZLE);
        d->error_segment = static_cast<int>(PathSegment::NOZZLE);
        const PathPlan& plan = parallel_plan(*d);
        const Route& r = plan.routes[1];
        CHECK(r.style[0].wall == TubeWall::Active);
        CHECK(r.style[1].wall == TubeWall::Error);
        CHECK(plan.routes[0].style[1].wall == TubeWall::Plain);
    }
    SECTION("MIXED direct lane") {
        auto d = make_data(helix::PathTopology::MIXED);
        d->slot_is_hub_routed[2] = true;
        d->slot_is_hub_routed[3] = true;
        load_active(*d, 0, PathSegment::NOZZLE);
        d->error_segment = static_cast<int>(PathSegment::NOZZLE);
        const PathPlan& plan = mixed_plan(*d);
        CHECK(plan.routes[0].style[1].wall == TubeWall::Error);
        // A direct lane is mounted: the idle hub trunk is not its route.
        CHECK(plan.routes[plan.trunk_route].style[0].wall == TubeWall::Plain);
    }
    SECTION("MIXED idle trunk with nothing mounted") {
        auto d = make_data(helix::PathTopology::MIXED);
        d->slot_is_hub_routed[2] = true;
        d->slot_is_hub_routed[3] = true;
        d->error_segment = static_cast<int>(PathSegment::NOZZLE);
        const PathPlan& plan = mixed_plan(*d);
        CHECK(plan.active_route == -1);
        CHECK(plan.routes[plan.trunk_route].style[0].wall == TubeWall::Error);
    }
}

TEST_CASE("FilamentPath plan: MIXED lane bands do not wait on a toolhead sensor",
          "[filament-path][plan]") {
    auto d = make_data(helix::PathTopology::MIXED);
    d->has_toolhead_sensor = false;
    d->slot_is_hub_routed[2] = true;
    d->slot_is_hub_routed[3] = true;
    CHECK(mixed_plan(*d).band_count == 4);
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

TEST_CASE("FilamentPath offpage: a stub exists only on a side that has units",
          "[filament-path][plan][offpage]") {
    auto d = make_data(helix::PathTopology::HUB);
    const LinearHubFrame none = frame_with_offpage(*d, 0, false, 0, false);
    CHECK_FALSE(none.stubs[0].present);
    CHECK_FALSE(none.stubs[1].present);

    const LinearHubFrame left = frame_with_offpage(*d, 2, false, 0, false);
    CHECK(left.stubs[0].present);
    CHECK_FALSE(left.stubs[1].present);
    CHECK(left.stubs[0].count == 2);

    const LinearHubFrame right = frame_with_offpage(*d, 0, false, 7, true);
    CHECK_FALSE(right.stubs[0].present);
    CHECK(right.stubs[1].present);
    CHECK(right.stubs[1].count == 7);

    const LinearHubFrame both = frame_with_offpage(*d, 1, false, 3, false);
    CHECK(both.stubs[0].present);
    CHECK(both.stubs[1].present);
}

TEST_CASE("FilamentPath offpage: the drying flag belongs to the side that holds the drying unit",
          "[filament-path][plan][offpage]") {
    auto d = make_data(helix::PathTopology::HUB);
    const LinearHubFrame f = frame_with_offpage(*d, 2, false, 7, true);
    CHECK_FALSE(f.stubs[0].drying);
    CHECK(f.stubs[1].drying);
    const LinearHubFrame g = frame_with_offpage(*d, 2, true, 7, false);
    CHECK(g.stubs[0].drying);
    CHECK_FALSE(g.stubs[1].drying);
}

TEST_CASE("FilamentPath offpage: the lanes and the hub keep their places from page to page",
          "[filament-path][plan][offpage]") {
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

TEST_CASE("FilamentPath offpage: no hub box, no stub", "[filament-path][plan][offpage]") {
    auto linear = make_data(helix::PathTopology::LINEAR);
    const LinearHubFrame lf = frame_with_offpage(*linear, 2, true, 2, true);
    CHECK_FALSE(lf.stubs[0].present);
    CHECK_FALSE(lf.stubs[1].present);

    auto on_head = make_data(helix::PathTopology::HUB);
    on_head->hub_on_toolhead = true;
    const LinearHubFrame hf = frame_with_offpage(*on_head, 2, false, 2, false);
    CHECK_FALSE(hf.stubs[0].present);
    CHECK_FALSE(hf.stubs[1].present);
}

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath offpage: the label reads N units, 1 unit for one",
                 "[filament-path][plan][offpage]") {
    CHECK(offpage_label_text(1) == "1 unit");
    CHECK(offpage_label_text(2) == "2 units");
    CHECK(offpage_label_text(11) == "11 units");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath offpage: the hub box getter is the box the renderer draws",
                 "[filament-path][plan][offpage]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    ui_filament_path_canvas_set_offpage_units(w, 2, false, 3, true);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.hub_valid);
    lv_area_t box;
    REQUIRE(ui_filament_path_canvas_get_hub_box(w, &box));
    CHECK(area_eq(box, d->hits.hub));
    // The chips stand beside it: the hub is the plain one, as wide and in the same place.
    ui_filament_path_canvas_set_offpage_units(w, 0, false, 0, false);
    lv_area_t plain;
    REQUIRE(ui_filament_path_canvas_get_hub_box(w, &plain));
    CHECK(area_eq(box, plain));
}

TEST_CASE("FilamentPath offpage: a chip stands beside the hub, centered on it, inside the canvas",
          "[filament-path][plan][offpage]") {
    const lv_area_t hub = {100, 50, 200, 70};
    const lv_area_t left = offpage_chip_rect(0, hub, 40, 20, 6, 0, 400);
    CHECK(left.x2 == hub.x1 - 6);
    CHECK(left.x1 == left.x2 - 40);
    CHECK((left.y1 + left.y2) / 2 == (hub.y1 + hub.y2) / 2);
    const lv_area_t right = offpage_chip_rect(1, hub, 40, 20, 6, 0, 400);
    CHECK(right.x1 == hub.x2 + 6);
    // Short of room it keeps inside the bounds.
    const lv_area_t tight = offpage_chip_rect(0, hub, 40, 20, 6, 80, 400);
    CHECK(tight.x1 == 80);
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

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: a chip hung under a steep bus never reaches the head's band",
                 "[filament-path][plan][offpage][bus]") {
    const int32_t height = GENERATE(110, 130, 150, 170);
    const int32_t step = GENERATE(20, 35);
    CAPTURE(height, step);
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    lv_obj_set_size(w, W, height);
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(height, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_offpage_units(w, 2, false, 3, false);
    lv_obj_t* grid = lv_obj_create(test_screen());
    lv_obj_set_size(grid, W, 20);
    lv_obj_set_style_pad_all(grid, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(grid, LV_FLEX_FLOW_ROW);
    for (int i = 0; i < 4; ++i)
        lv_obj_set_size(lv_obj_create(grid), 100, 20);
    ui_filament_path_canvas_set_slot_grid(w, grid);
    ui_filament_path_canvas_set_lane_entry(w, 10);
    for (int i = 0; i < 4; ++i)
        ui_filament_path_canvas_set_lane_entry_rise(w, i, step * (3 - i));
    render(*this, w);
    const FilamentPathData* d = get_data(w);
    const LinearHubFrame f = widget_frame(w);
    for (int side = 0; side < 2; ++side) {
        CAPTURE(side);
        if (!d->hits.offpage_valid[side])
            continue;
        const lv_area_t& chip = d->hits.offpage[side];
        CAPTURE(chip.y1, chip.y2, f.toolhead_y, f.bypass_merge_y);
        CHECK(chip.y2 < f.toolhead_y - f.sensor_r);
        if (d->show_bypass)
            CHECK(chip.y2 < f.bypass_merge_y - d->theme.tube_gauge / 2);
    }
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "FilamentPath offpage: a tap in a lane's zone past a chip's drawn edge is the lane's",
    "[filament-path][plan][offpage][hits]") {
    // A short canvas, where the chip's finger-sized target reaches up into the lanes' zone.
    constexpr int32_t kShortH = 110;
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    lv_obj_set_size(w, W, kShortH);
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(kShortH, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_offpage_units(w, 2, false, 3, false);
    static std::vector<int> lanes_tapped;
    static std::vector<int> chips_tapped;
    lanes_tapped.clear();
    chips_tapped.clear();
    ui_filament_path_canvas_set_slot_callback(
        w, [](int slot, void*) { lanes_tapped.push_back(slot); }, nullptr);
    ui_filament_path_canvas_set_offpage_callback(
        w, [](int side, void*) { chips_tapped.push_back(side); }, nullptr);
    render(*this, w);

    const FilamentPathData* d = get_data(w);
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    const int32_t entry_y = c.y1 + (int32_t)(kShortH * kEntryYRatio);
    const int32_t prep_y = c.y1 + (int32_t)(kShortH * kPrepYRatio);
    const lv_point_t here{c.x1, c.y1};

    // Where the chip's finger target, and not the chip, meets a lane's tap zone.
    std::optional<lv_point_t> spot;
    int lane = -1;
    for (int side = 0; side < 2 && !spot; ++side) {
        if (!d->hits.offpage_valid[side])
            continue;
        const lv_area_t& chip = d->hits.offpage[side];
        for (int32_t y = entry_y - kEntryHitMarginTop; y <= prep_y + kEntryHitMarginBottom && !spot;
             ++y) {
            for (int32_t x = c.x1; x <= c.x2 && !spot; ++x) {
                const lv_point_t p{x, y};
                for (int i = 0; i < d->slot_count; ++i) {
                    if (abs(x - get_slot_x(d, i, c.x1)) < 20 &&
                        helix::ui::recorded_box_hit(p, chip, d->hits.origin, here, 4,
                                                    helix::ui::kPathFingerPx) &&
                        !helix::ui::recorded_box_hit(p, chip, d->hits.origin, here, 0)) {
                        spot = p;
                        lane = i;
                        break;
                    }
                }
            }
        }
    }
    REQUIRE(spot.has_value());

    UITest::init(test_screen());
    REQUIRE(UITest::click_at(spot->x, spot->y));
    process_lvgl(20);
    CHECK(lanes_tapped == std::vector<int>{lane});
    CHECK(chips_tapped.empty());
    UITest::cleanup();
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath offpage: a chip squeezed by the paging arrows never covers the hub",
                 "[filament-path][plan][offpage]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::HUB));
    // Drying units on both sides: each chip leads with the heat-wave glyph.
    ui_filament_path_canvas_set_offpage_units(w, 6, true, 3, true);
    render(*this, w);
    const FilamentPathData* d = get_data(w);
    REQUIRE(d->hits.hub_valid);
    const lv_area_t hub0 = d->hits.hub;
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    // The arrows' room ends a short chip's width from the hub: "+6" fits there, "+6" and its
    // glyph do not.
    const int32_t reserve = GENERATE(10, 20, 30, 40);
    CAPTURE(reserve);
    ui_filament_path_canvas_set_edge_reserve(w, hub0.x1 - c.x1 - reserve);
    render(*this, w);

    const lv_area_t& hub = d->hits.hub;
    for (int side = 0; side < 2; ++side) {
        CAPTURE(side);
        if (!d->hits.offpage_valid[side])
            continue;
        const lv_area_t& chip = d->hits.offpage[side];
        CHECK((chip.x2 < hub.x1 || chip.x1 > hub.x2));
        // Nor into the arrows' room on the hub's rows.
        CHECK(chip.x1 >= c.x1 + d->edge_reserve);
        CHECK(chip.x2 <= c.x2 + 1 - d->edge_reserve);
    }
    if (d->hits.offpage_valid[0] && d->hits.offpage_valid[1])
        CHECK(d->hits.offpage[0].x2 < d->hits.offpage[1].x1);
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

TEST_CASE("FilamentPath: the bus runs parallel to the unit's edge whatever each lane drops",
          "[filament-path][plan][bus]") {
    // Lanes whose bands drop unequal lengths start the bus at points off any one line.
    SlopedHub s = sloped_hub(12);
    const int32_t drops[4] = {12, 26, 12, 20};
    for (int i = 0; i < 4; i++)
        s.d->lane_band_drop[i] = drops[i];
    s.f = compute_linear_hub_frame(*s.d, s.g);
    const LinearHubFrame& f = s.f;
    REQUIRE(f.hub_face);
    pg::MergeLaneIn starts[4];
    for (int i = 0; i < 4; ++i)
        starts[i] = {f.hub_bus[i].pts[0].x, f.hub_bus[i].pts[0].y};
    const float edge = unit_edge_slope(*s.d, s.g);
    REQUIRE(edge > 0.05f);
    REQUIRE(pg::merge_bus_slope(starts, 4) != Catch::Approx(edge).margin(0.01));
    CHECK(f.hub_face->slope == Catch::Approx(edge));
    // Every lane beside the hub meets the bus on one line at the edge's slope, none climbing.
    const lv_area_t box = hub_box_drawn_area(*s.d, s.g, f);
    const float cx = (float)(box.x1 + box.x2) / 2.0f;
    int beside = 0;
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const pg::PathPoint* p = f.hub_bus[i].pts;
        CHECK(p[1].y >= p[0].y);
        if (p[0].x >= (float)box.x1 && p[0].x <= (float)box.x2)
            continue;
        ++beside;
        CHECK(p[1].y == Catch::Approx(line_y(cx, (float)f.hub_y, edge, p[1].x)).margin(0.01));
    }
    CHECK(beside >= 2);
}

TEST_CASE("FilamentPath: a tappable hub on the bus is laid out as wide as it is drawn",
          "[filament-path][plan][bus]") {
    // Under a view scale a hub with a gear and its buffer meter: the frame's face and the box
    // drawn on it place the gear alike, so lanes right of it end at the drawn box's right face.
    SlopedHub s = sloped_hub(12, &noto_sans_12);
    s.d->hub_callback = [](lv_point_t, void*) {};
    s.d->hub_has_actions = true;
    s.f = compute_linear_hub_frame(*s.d, s.g);
    const LinearHubFrame& f = s.f;
    REQUIRE(f.hub_face);
    REQUIRE(hub_section_interactive(*s.d));
    const lv_area_t box = hub_box_drawn_area(*s.d, s.g, f);
    CAPTURE(box.x1, box.x2, f.hub_face->cx, f.hub_face->half_w);
    CHECK((float)box.x1 == Catch::Approx(f.hub_face->cx - f.hub_face->half_w).margin(0.5));
    CHECK((float)box.x2 == Catch::Approx(f.hub_face->cx + f.hub_face->half_w).margin(0.5));
    int right = 0;
    for (int i = 0; i < 4; ++i) {
        const pg::PathPoint* p = f.hub_bus[i].pts;
        if (p[0].x <= (float)box.x2)
            continue;
        ++right;
        CAPTURE(i, p[2].x);
        CHECK(p[2].x == Catch::Approx((float)box.x2).margin(0.5));
    }
    CHECK(right > 0);
}

TEST_CASE("FilamentPath: a sloped hub's corners keep clear of the bypass merge under it",
          "[filament-path][plan][bus]") {
    const int32_t step = GENERATE(12, 25);
    CAPTURE(step);
    const SlopedHub s = sloped_hub(step);
    REQUIRE(s.d->show_bypass);
    REQUIRE(s.f.hub_face->slope > 0.0f);
    const lv_area_t box = hub_box_drawn_area(*s.d, s.g, s.f);
    CAPTURE(box.y2, s.f.bypass_merge_y, s.f.toolhead_y);
    // Its downhill corner stands above the bypass merge's tube and the head's band.
    CHECK(box.y2 < s.f.bypass_merge_y - s.d->theme.tube_gauge / 2);
    CHECK(box.y2 < s.f.toolhead_y - s.f.sensor_r);
}

TEST_CASE("FilamentPath: a hub sheared under half a pixel is the plain box",
          "[filament-path][plan][bus]") {
    const auto reach = [](float slope, float half_w) {
        return pg::HubFace{0.0f, 0.0f, half_w, 10.0f, slope}.reach();
    };
    CHECK(reach(0.005f, 40.0f) == 0);
    CHECK(reach(0.0125f, 40.0f) == 1);
    CHECK(reach(-0.1f, 40.5f) == 4);
    SlopedHub s = sloped_hub(0);
    REQUIRE(s.f.hub_face);
    s.f.hub_face->slope = 0.005f;
    const lv_area_t box = hub_box_drawn_area(*s.d, s.g, s.f);
    CHECK(box.y1 == s.f.hub_y - s.f.hub_h / 2);
    CHECK(box.y2 == s.f.hub_y + s.f.hub_h / 2);
}

TEST_CASE("FilamentPath: a lane's exit mark lies along the line its lanes start on",
          "[filament-path][plan][bus]") {
    SlopedHub s = sloped_hub(16);
    FilamentPathData& d = *s.d;
    d.art_sensors = true;
    s.f = compute_linear_hub_frame(d, s.g);
    static PathPlan plan;
    plan_linear_hub(s.f, d, s.g, plan);
    const float k = lane_starts_slope(d, s.g, s.f);
    CHECK(k == Catch::Approx((float)(lane_start_y(d, s.f, 3) - lane_start_y(d, s.f, 0)) /
                             (float)(s.g.slot_x[3] - s.g.slot_x[0])));
    REQUIRE(k > 0.1f);
    int marks = 0;
    for (int b = 0; b < plan.band_count; ++b) {
        const SensorBand& band = plan.bands[b];
        for (int i = 0; i < 4; ++i) {
            if (!near(band.at, (float)s.g.slot_x[i], (float)lane_start_y(d, s.f, i), 0.5f))
                continue;
            CAPTURE(i, band.tangent.x, band.tangent.y);
            // Across the tube along (1, k): the bar's slope is the lanes' line's.
            CHECK(-band.tangent.x / band.tangent.y == Catch::Approx(k).margin(1e-4));
            ++marks;
        }
    }
    CHECK(marks == 4);
}

TEST_CASE("FilamentPath: a lane staged at an ACE's hub fills its run up to the hub's inlet",
          "[filament-path][plan][bus][sensor_bound]") {
    SlopedHub s = sloped_hub(12);
    FilamentPathData& d = *s.d;
    d.art_sensors = true;
    d.buffer_present = false;
    d.buffer_in_hub = false;
    // Lane 0 staged: its load sensor reads, the hub's does not; nothing at the head.
    d.slot_filament_states[0] = {PathSegment::LANE, kSlotColors[0]};
    const auto filled_end = [&](bool at_hub) {
        for (int i = 0; i < 4; ++i)
            d.slot_load_sensor[i] = at_hub ? helix::ui::LoadSensorPlace::HubInlet
                                           : helix::ui::LoadSensorPlace::LaneExit;
        s.f = compute_linear_hub_frame(d, s.g);
        static PathPlan plan;
        plan_linear_hub(s.f, d, s.g, plan);
        const pg::FilamentPath filled = filled_prefix(plan.routes[0]);
        REQUIRE(filled.count > 0);
        return seg_end(filled.segs[filled.count - 1]);
    };
    // An ACE's lane: filled down its drop and along the bus to the hub's face, no further.
    const pg::PathPoint ace = filled_end(true);
    CHECK(near(ace, s.f.hub_bus[0].pts[2].x, s.f.hub_bus[0].pts[2].y, 0.5f));
    // A Box Turtle's lane, the same readings: its load switch at the lane's exit stops it on
    // the stub there.
    const pg::PathPoint turtle = filled_end(false);
    CHECK(near(turtle, (float)s.g.slot_x[0], (float)lane_band_y(d, s.f, 0), 0.5f));
    // Tool-loaded, an ACE's lane fills on through the hub to the head.
    d.slot_filament_states[0] = {PathSegment::NOZZLE, kSlotColors[0]};
    load_active(d, 0, PathSegment::NOZZLE);
    for (int i = 0; i < 4; ++i)
        d.slot_load_sensor[i] =
            true ? helix::ui::LoadSensorPlace::HubInlet : helix::ui::LoadSensorPlace::LaneExit;
    s.f = compute_linear_hub_frame(d, s.g);
    static PathPlan loaded;
    plan_linear_hub(s.f, d, s.g, loaded);
    const pg::FilamentPath through = filled_prefix(loaded.routes[loaded.active_route]);
    REQUIRE(through.count > 0);
    CHECK(near(seg_end(through.segs[through.count - 1]), (float)s.f.center_x, (float)s.f.inlet_y,
               0.5f));
}

TEST_CASE("FilamentPath: every lane staged at an ACE's hub fills in its color; only the active "
          "lane glows, on top",
          "[filament-path][plan][bus][sensor_bound]") {
    SlopedHub s = sloped_hub(12);
    FilamentPathData& d = *s.d;
    d.art_sensors = true;
    d.buffer_present = false;
    d.buffer_in_hub = false;
    for (int i = 0; i < 4; ++i)
        d.slot_load_sensor[i] =
            true ? helix::ui::LoadSensorPlace::HubInlet : helix::ui::LoadSensorPlace::LaneExit;
    // Lanes 1 and 2 staged at the hub, lane 3 loaded through to the head.
    d.slot_filament_states[1] = {PathSegment::LANE, kSlotColors[1]};
    d.slot_filament_states[2] = {PathSegment::LANE, kSlotColors[2]};
    d.slot_filament_states[3] = {PathSegment::NOZZLE, kSlotColors[3]};
    load_active(d, 3, PathSegment::NOZZLE);
    s.f = compute_linear_hub_frame(d, s.g);
    static PathPlan plan;
    plan_linear_hub(s.f, d, s.g, plan);
    // Each staged lane fills to the hub's face in its own color, with a plain wall: no glow.
    for (const int i : {1, 2}) {
        CAPTURE(i);
        const Route& r = plan.routes[i];
        const pg::FilamentPath filled = filled_prefix(r);
        REQUIRE(filled.count > 0);
        CHECK(near(seg_end(filled.segs[filled.count - 1]), s.f.hub_bus[i].pts[2].x,
                   s.f.hub_bus[i].pts[2].y, 0.5f));
        bool glow = false, own_color = true;
        for (int k = 0; k < r.path.count; ++k) {
            glow = glow || r.style[k].wall == TubeWall::Active;
            if (r.style[k].filled)
                own_color = own_color && lv_color_eq(r.style[k].bore, lv_color_hex(kSlotColors[i]));
        }
        CHECK_FALSE(glow);
        CHECK(own_color);
    }
    // The loaded lane glows and is painted over them.
    bool active_glows = false;
    for (int k = 0; k < plan.routes[3].path.count; ++k)
        active_glows = active_glows || plan.routes[3].style[k].wall == TubeWall::Active;
    CHECK(active_glows);
    const int top = plan.top_route >= 0 ? plan.top_route : plan.active_route;
    CHECK(top == 3);
}

TEST_CASE("FilamentPath: a hub stands on its bus as high as the bus runs: the drops stay short",
          "[filament-path][plan][bus]") {
    const int32_t step = GENERATE(0, 12, 25);
    CAPTURE(step);
    SlopedHub s = sloped_hub(step);
    // A drawn unit's lane numbers stand on its face, a band's drop under each lane's start.
    for (int i = 0; i < 4; ++i)
        s.d->lane_band_drop[i] = 2;
    s.g.height = linear_hub_required_height(*s.d, s.g);
    s.f = compute_linear_hub_frame(*s.d, s.g);
    const LinearHubFrame& f = s.f;
    pg::MergeLaneIn starts[4];
    for (int i = 0; i < 4; ++i)
        starts[i] = {f.hub_bus[i].pts[0].x, f.hub_bus[i].pts[0].y};
    // Its top at the highest the bus lets it stand, wherever the lanes take their taps.
    const int32_t highest = (int32_t)std::ceil(hub_bus_top(*s.d, f, starts, 4));
    CHECK(f.hub_y - f.hub_h / 2 == highest);
    // Each lane beside it drops only as far as the hub's half height and a sensor band's room,
    // a fillet's legs, or the rise of a downhill lane's run back up the bus, whichever is more;
    // and none climbs above its own start.
    const float k = f.bus_slope;
    float climb = 0.0f;
    for (int i = 0; i < 4; ++i) {
        const float dx = starts[i].slot_x - (float)f.center_x;
        if (dx * k > 0.0f)
            climb = std::max(climb, std::fabs(k) *
                                        std::max(0.0f, std::fabs(dx) - (float)f.hub_box_w / 2.0f));
    }
    const float drop =
        std::max({hub_junction_drop(*s.d, f), 1.5f * pg::merge_bus_leg(kScaledFillet), climb});
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        const pg::MergeLaneOut& lane = f.hub_bus[i];
        CHECK(lane.pts[2].y >= lane.pts[0].y);
        if (lane.pts[2].x == lane.pts[0].x)
            continue; // over the hub: into its top edge
        CHECK(lane.pts[1].y - lane.pts[0].y <= drop + 1.0f);
    }
}

TEST_CASE("FilamentPath: a hub takes its bus's whole slant at the level box's height",
          "[filament-path][plan][bus]") {
    const int32_t step = GENERATE(0, 12, 30);
    CAPTURE(step);
    const SlopedHub level = sloped_hub(0, &noto_sans_12);
    const SlopedHub s = sloped_hub(step, &noto_sans_12);
    const LinearHubFrame& f = s.f;
    const float bus = unit_edge_slope(*s.d, s.g);
    CAPTURE(bus, f.hub_face->slope, f.hub_h, level.f.hub_h);
    CHECK(f.hub_face->slope == Catch::Approx(bus));
    // Its label shears with the face, so the box needs no extra height for it.
    CHECK(f.hub_h == level.f.hub_h);
}

TEST_CASE("FilamentPath: a lone lane turns along the bus to the trunk, filleted, never kinked",
          "[filament-path][plan][bus]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->slot_count = 1;
    d->view_hub_h = 24;
    d->view_unit = 10.0f;
    REQUIRE(hub_is_bare(*d));
    load_active(*d, 0, PathSegment::NOZZLE);
    BaseGeometry g = geometry();
    // Beside the trunk, and over where its hub would stand.
    const int32_t offset = GENERATE(-150, 10);
    CAPTURE(offset);
    g.slot_x[0] = g.center_x + offset;
    const LinearHubFrame f = compute_linear_hub_frame(*d, g);
    REQUIRE(f.hub_face);
    static PathPlan plan;
    plan_linear_hub(f, *d, g, plan);
    const pg::FilamentPath& p = plan.routes[0].path;
    CHECK(contiguous(p));
    int arcs = 0;
    for (int k = 0; k < p.count; ++k) {
        const pg::PathSeg& seg = p.segs[k];
        CAPTURE(k, seg.p0.x, seg.p0.y, seg.p1.x, seg.p1.y);
        if (seg.type == pg::PathSeg::ARC) {
            ++arcs;
            continue;
        }
        // Straight runs are level or plumb: no diagonal.
        CHECK((std::fabs(seg.p1.x - seg.p0.x) < 0.01f || std::fabs(seg.p1.y - seg.p0.y) < 0.01f));
    }
    // Both corners, onto the bus's row and down the trunk, turn on a fillet.
    CHECK(arcs >= 2);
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

TEST_CASE("FilamentPath: a lane runs onto the bus, into the hub's face, and leaves by its bottom",
          "[filament-path][plan][bus]") {
    const SlopedHub s = sloped_hub(12);
    FilamentPathData& d = *s.d;
    d.active_slot = 3;
    d.slot_filament_states[3].segment = helix::PathSegment::NOZZLE;
    d.slot_filament_states[3].color = 0xFF8000;
    d.filament_segment = static_cast<int>(helix::PathSegment::NOZZLE);
    const LinearHubFrame f = compute_linear_hub_frame(d, s.g);
    static PathPlan plan;
    plan_linear_hub(f, d, s.g, plan);
    const pg::FilamentPath& p = plan.routes[3].path;
    const float len = pg::path_length(p);
    const lv_area_t box = hub_box_drawn_area(d, s.g, f);
    // Walking it, it reaches the hub's right face on the bus, then its outlet straight under
    // the center.
    const pg::PathPoint face = f.hub_bus[3].pts[2];
    REQUIRE(face.x == (float)box.x2);
    float least = 1e9f, at_face = -1.0f, at_outlet = -1.0f;
    for (int i = 0; i <= 2000; ++i) {
        const float t = len * (float)i / 2000.0f;
        const pg::PathPoint q = pg::path_point_at(p, t);
        const float dist = std::hypot(q.x - face.x, q.y - face.y);
        if (dist < least) {
            least = dist;
            at_face = t;
        }
        if (at_outlet < 0 && std::fabs(q.x - (float)f.center_x) < 0.5f &&
            std::fabs(q.y - (float)f.output_y) < 0.5f)
            at_outlet = t;
    }
    CHECK(least < 0.5f);
    REQUIRE(at_outlet > 0.0f);
    CHECK(at_outlet > at_face);
    // One unbroken centerline, through the hub from its face to its outlet.
    CHECK(contiguous(p));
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

TEST_CASE_METHOD(LVGLTestFixture, "FilamentPath: PARALLEL ignores whether a hub feeds a toolhead",
                 "[filament-path][plan][hits]") {
    lv_obj_t* w = make_canvas(test_screen(), static_cast<int>(helix::PathTopology::PARALLEL));
    ui_filament_path_canvas_set_show_bypass(w, true);
    ui_filament_path_canvas_set_feeds_toolhead(w, false);
    render(*this, w);

    int32_t mx = 0;
    int32_t my = 0;
    CHECK(ui_filament_path_canvas_get_bypass_merge_pos(w, &mx, &my));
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

TEST_CASE_METHOD(LVGLTestFixture,
                 "FilamentPath: the hub a lower bypass spool must clear is the same whatever spot "
                 "the spool held before",
                 "[filament-path][plan][hits][bypass]") {
    // A 12-lane selector whose bar, with its label and gear, would run past the spool's left
    // edge at its default spot.
    helix::test::ScopedGeometry micro(480, 272);
    constexpr int lanes = 12;
    constexpr int32_t kW = 240;
    constexpr int32_t kH = 151;
    lv_obj_t* w = ui_filament_path_canvas_create(test_screen());
    lv_obj_set_size(w, kW, kH);
    ui_filament_path_canvas_set_slot_count(w, lanes);
    ui_filament_path_canvas_set_slot_width(w, 20);
    ui_filament_path_canvas_set_slot_overlap(w, 3);
    ui_filament_path_canvas_set_topology(w, static_cast<int>(helix::PathTopology::LINEAR));
    ui_filament_path_canvas_set_view_scale(
        w, helix::ui::path_view_scale(kH, helix::ui::kPathTubeLimits));
    ui_filament_path_canvas_set_show_bypass(w, true);
    ui_filament_path_canvas_set_hub_callback(w, [](lv_point_t, void*) {}, nullptr);
    ui_filament_path_canvas_set_hub_actions(w, true);
    render(*this, w);

    int32_t home_x = 0;
    REQUIRE(helix::ui::filament_path_get_bypass_home(w, &home_x, nullptr));
    const int32_t home_spool_left = home_x - helix::ui::ams_slot_spool_size() / 2;
    lv_area_t clipped, natural;
    REQUIRE(ui_filament_path_canvas_get_hub_box(w, &clipped));
    REQUIRE(helix::ui::filament_path_get_hub_box_unclipped(w, &natural));
    CAPTURE(home_spool_left, clipped.x2, natural.x2);
    // The case at hand: the bar would run past the home spool's left edge, and is cut short.
    REQUIRE(natural.x2 > home_spool_left);
    REQUIRE(clipped.x2 < natural.x2);

    // Whatever spot the spool held, the hub it must clear below the unit is the same.
    lv_area_t c;
    lv_obj_get_coords(w, &c);
    helix::ui::filament_path_set_bypass_spot(w, home_x - c.x1 - 30,
                                             2 * helix::ui::ams_slot_spool_size());
    lv_area_t again;
    REQUIRE(helix::ui::filament_path_get_hub_box_unclipped(w, &again));
    CHECK(again.x2 == natural.x2);
    CHECK(again.x1 == natural.x1);

    // Standing below the unit, the spool clips nothing: the bar is drawn whole.
    helix::ui::filament_path_set_bypass_spot(w, home_x - c.x1 + 20, 80, /*side_entry=*/true);
    lv_area_t below;
    REQUIRE(ui_filament_path_canvas_get_hub_box(w, &below));
    CHECK(below.x2 == natural.x2);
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

TEST_CASE("FilamentPath plan: the bypass route fills only while the bypass is engaged",
          "[filament-path][plan][sensor_bound]") {
    auto d = make_data(helix::PathTopology::HUB);
    d->active_slot = -1;
    SECTION("disengaged: nothing in it") {
        const PathPlan& plan = plan_for(*d);
        REQUIRE(plan.bypass_route >= 0);
        CHECK(filled_prefix(plan.routes[plan.bypass_route]).count == 0);
    }
    SECTION("engaged: filled to the head") {
        d->bypass_active = true;
        const PathPlan& plan = plan_for(*d);
        REQUIRE(plan.bypass_route >= 0);
        const Route& b = plan.routes[plan.bypass_route];
        const pg::FilamentPath filled = filled_prefix(b);
        REQUIRE(filled.count == b.path.count);
        CHECK(near(seg_end(filled.segs[filled.count - 1]), 200, kInletY));
    }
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
