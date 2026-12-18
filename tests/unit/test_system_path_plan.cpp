// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The multi-unit overview's route plan. Single-tool cases run on a 400x400
// frame with unit stems at x = 100 and 300 and the default glyph at extruder
// scale 10: entry 20, hub sensor 78, merge 117, hub 189 (h 48, bottom 213),
// nozzle 346 (top 326, glyph bottom 372).

#include "ui_system_path_canvas.h"
#include "ui_toolhead_badge.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "filament_path_test_helpers.h"
#include "settings_manager.h"
#include "src/ui/filament/ui_system_path_plan.h"
#include "toolhead_art.h"
#include "unit_colors.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::syspath;
using namespace helix::ui::fpath;
using namespace fpath_test;
using helix::PathSegment;

namespace {

const lv_color_t IDLE = lv_color_hex(0x555555);
const lv_color_t kBg = lv_color_hex(0x202020);
const lv_color_t kAccent = lv_color_hex(0x3399FF);
constexpr uint32_t ACTIVE = 0xE53935;
constexpr uint32_t kOwl = 0x1E88E5;
constexpr lv_area_t AREA = {0, 0, 399, 399};

// Two HUB units (a Box Turtle and a Night Owl) on one toolhead, both with hub
// sensors; unit 0 is active and loaded to the nozzle.
std::unique_ptr<SystemPathData> multi() {
    auto d = std::make_unique<SystemPathData>();
    d->unit_count = 2;
    d->unit_x_positions[0] = 100;
    d->unit_x_positions[1] = 300;
    for (int u = 0; u < 2; u++) {
        d->unit_topology[u] = 1;
        d->unit_tool_count[u] = 1;
        d->unit_has_hub_sensor[u] = true;
    }
    d->total_tools = 1;
    d->active_unit = 0;
    d->active_color = ACTIVE;
    d->filament_loaded = true;
    d->filament_segment = PathSegment::NOZZLE;
    d->unit_hub_triggered[0] = true;
    d->color_idle = IDLE;
    d->color_bg = kBg;
    d->color_accent = kAccent;
    d->color_error = lv_color_hex(0xFF0000);
    d->color_hub_bg = lv_color_hex(0x333333);
    return d;
}

PathPlan& plan_of(const SystemPathData& d) {
    static PathPlan plan;
    OverviewBoxes boxes;
    plan_overview(d, compute_sys_layout(d, AREA), plan, boxes);
    return plan;
}

// A segment of the route ends exactly at @p p.
bool on_route(const Route& r, pg::PathPoint p) {
    for (int i = 0; i < r.path.count; i++)
        if (near(seg_end(r.path.segs[i]), p.x, p.y, 0.5f))
            return true;
    return false;
}

} // namespace

TEST_CASE("Overview plan: each unit's route is one plain line from its stem",
          "[system_path][filament_path]") {
    auto d = multi();
    const PathPlan& plan = plan_of(*d);
    REQUIRE(plan.dropped == 0);
    REQUIRE(plan.route_count == 2); // the active unit owns the trunk
    CHECK(plan.active_route == 0);

    for (int u = 0; u < 2; u++) {
        CAPTURE(u);
        const Route& r = plan.routes[u];
        CHECK(contiguous(r.path));
        CHECK(near(seg_start(r.path.segs[0]), (float)d->unit_x_positions[u], 20, 0.5f));
    }
    // Hub sensors stay on the unit pages: the overview's tubes carry no bands.
    CHECK(plan.band_count == 0);

    // The active route runs on, unbroken, to the nozzle top.
    const Route& active = plan.routes[0];
    CHECK(near(seg_end(active.path.segs[active.path.count - 1]), 200, 315, 0.5f));
    for (int i = 0; i < active.path.count; i++) {
        CAPTURE(i);
        if (!active.style[i].painted)
            continue;
        CHECK(active.style[i].wall == TubeWall::Active);
        CHECK(active.style[i].filled);
        CHECK(lv_color_eq(active.style[i].bore, lv_color_hex(ACTIVE)));
    }
    // The inactive unit is an empty tube.
    for (int i = 0; i < plan.routes[1].path.count; i++)
        CHECK_FALSE(plan.routes[1].style[i].filled);
}

TEST_CASE("Overview plan: a unit stem placed past the canvas edge is drawn on the canvas",
          "[system_path][filament_path]") {
    // A card laid out wider than the canvas reports a center the canvas cannot reach.
    auto d = multi();
    d->unit_x_positions[1] = 1000;
    const PathPlan& plan = plan_of(*d);
    const SysLayout L = compute_sys_layout(*d, AREA);
    REQUIRE(plan.route_count == 2);
    const pg::PathPoint stem = seg_start(plan.routes[1].path.segs[0]);
    CHECK(stem.x <= (float)(L.x_off + L.width));
    CHECK(stem.x > (float)d->unit_x_positions[0]);
}

TEST_CASE("Overview layout: the toolheads stand on their glyph-bottom line",
          "[system_path][filament_path]") {
    auto d = multi();
    const SysLayout single = compute_sys_layout(*d, AREA);
    CHECK(single.nozzle_y == 346);
    // One toolhead: the lines start converging just under the cards, and the hub stands nearer
    // the cards than the toolhead, leaving the long straight run to the head.
    CHECK(single.merge_y - single.entry_y < (single.nozzle_y - single.entry_y) / 10);
    CHECK(single.hub_y - single.entry_y < single.nozzle_y - single.hub_y);

    d->total_tools = 3;
    const SysLayout row = compute_sys_layout(*d, AREA);
    REQUIRE(row.multi_tool);
    // The tool row's glyphs (scale 7, bottom 19 below center) stand on 320.
    CHECK(small_tool_scale(*d) == 7);
    CHECK(row.tools_y == 320 - 19);
}

TEST_CASE("Overview plan: the trunk ends at each toolhead style's own inlet",
          "[system_path][filament_path]") {
    auto d = multi();
    // An art head whose inlet sits below its glyph's top edge, so the loop covers more
    // than the top-edge rule.
    bool art_inlet_seen = false;
    for (int s = static_cast<int>(helix::ToolheadStyle::DEFAULT); s <= helix::kLastToolheadStyle;
         s++) {
        CAPTURE(s);
        d->toolhead_style = static_cast<helix::ToolheadStyle>(s);
        const SysLayout L = compute_sys_layout(*d, AREA);
        const int32_t inlet_y =
            helix::ui::toolhead_inlet(d->toolhead_style, L.nozzle_y, d->extruder_scale).y;
        const int32_t glyph_top =
            helix::ui::toolhead_bounds(d->toolhead_style, 0, L.nozzle_y, d->extruder_scale).top;
        art_inlet_seen = art_inlet_seen || inlet_y > glyph_top;
        // A drawn (non-art) glyph takes the line at its top edge, not inside its body.
        if (!helix::ui::toolhead_art_for(d->toolhead_style)) {
            CHECK(inlet_y == glyph_top);
        }
        const Route& active = plan_of(*d).routes[0];
        CHECK(seg_end(active.path.segs[active.path.count - 1]).y == (float)inlet_y);
    }
    REQUIRE(art_inlet_seen);
}

TEST_CASE("Overview plan: an inactive unit loaded only to its hub leaves its line empty",
          "[system_path][filament_path][sensor_bound]") {
    auto d = multi();
    d->unit_hub_triggered[1] = true;
    d->unit_lane_segment[1] = PathSegment::OUTPUT;
    d->unit_lane_color[1] = kOwl;
    const PathPlan& plan = plan_of(*d);
    const Route& r = plan.routes[1];
    // No sensor between the unit's hub and the head reads it.
    CHECK(filled_prefix(r).count == 0);
    CHECK(r.style[0].wall == TubeWall::Plain);
}

TEST_CASE("Overview plan: an idle system keeps an idle trunk with its toolhead band",
          "[system_path][filament_path]") {
    auto d = multi();
    d->active_unit = -1;
    d->filament_loaded = false;
    d->filament_segment = PathSegment::NONE;
    d->unit_hub_triggered[0] = false;
    d->has_toolhead_sensor = true;
    const PathPlan& plan = plan_of(*d);
    REQUIRE(plan.trunk_route == 2);
    const Route& trunk = plan.routes[2];
    CHECK(contiguous(trunk.path));
    const SysLayout L = compute_sys_layout(*d, AREA);
    CHECK(near(seg_start(trunk.path.segs[0]), 200, (float)(L.hub_y + L.hub_h / 2), 0.5f));
    CHECK(near(seg_end(trunk.path.segs[trunk.path.count - 1]), 200, 315, 0.5f));
    REQUIRE(plan.band_count == 1);
    CHECK(plan.bands[0].state == BandState::Empty);
    CHECK(on_route(trunk, plan.bands[0].at));
}

TEST_CASE("Overview plan: an active bypass joins the trunk at the merge",
          "[system_path][filament_path]") {
    auto d = multi();
    d->has_bypass = true;
    d->bypass_active = true;
    d->bypass_color = kOwl;
    d->active_unit = -1;
    d->unit_hub_triggered[0] = false;
    const PathPlan& plan = plan_of(*d);
    const SysLayout L = compute_sys_layout(*d, AREA);
    REQUIRE(plan.bypass_route >= 0);
    REQUIRE(plan.trunk_route >= 0);
    const Route& bypass = plan.routes[plan.bypass_route];
    const Route& trunk = plan.routes[plan.trunk_route];
    CHECK(contiguous(bypass.path));
    // The idle trunk stops at the merge, where the bypass turns down to the nozzle.
    const pg::PathPoint merge = seg_end(trunk.path.segs[trunk.path.count - 1]);
    CHECK(on_route(bypass, merge));
    CHECK(near(merge, (float)L.center_x, merge.y));
    CHECK(near(seg_end(bypass.path.segs[bypass.path.count - 1]), (float)L.center_x, 315, 0.5f));
    CHECK(bypass.style[bypass.path.count - 1].filled);
    CHECK(lv_color_eq(bypass.style[bypass.path.count - 1].bore, lv_color_hex(kOwl)));
}

TEST_CASE("Overview plan: a span too short to clamp into yields its midpoint",
          "[system_path][filament_path]") {
    CHECK(clamp_span(10, 5, 20) == 10);
    CHECK(clamp_span(10, 15, 20) == 15);
    CHECK(clamp_span(10, 25, 20) == 20);
    CHECK(clamp_span(30, 0, 10) == 20);
    CHECK(clamp_span(30, 50, 10) == 20);
}

TEST_CASE("Overview plan: a bypass spool on a canvas too narrow for it stays centered",
          "[system_path][filament_path]") {
    auto d = multi();
    d->unit_count = 1;
    d->unit_x_positions[0] = 20;
    d->has_bypass = true;
    constexpr lv_area_t kNarrow = {0, 0, 39, 399};
    const BypassGeometry g = compute_bypass_geometry(*d, kNarrow);
    CHECK(g.bypass_x == 20);
}

TEST_CASE("Overview plan: tool routes on a short canvas stay between their ends",
          "[system_path][filament_path]") {
    auto d = multi();
    d->unit_count = 1;
    d->unit_x_positions[0] = 200;
    d->unit_topology[0] = 2;
    d->unit_tool_count[0] = 3;
    d->total_tools = 3;
    d->active_tool = 1;
    constexpr lv_area_t kShort = {0, 0, 399, 59};
    PathPlan plan;
    OverviewBoxes boxes;
    plan_overview(*d, compute_sys_layout(*d, kShort), plan, boxes);
    REQUIRE(plan.route_count == 3);
    for (int i = 0; i < plan.route_count; i++) {
        CAPTURE(i);
        const Route& r = plan.routes[i];
        CHECK(contiguous(r.path));
        const float top = seg_start(r.path.segs[0]).y;
        const float bottom = seg_end(r.path.segs[r.path.count - 1]).y;
        for (int k = 0; k < r.path.count; k++) {
            CAPTURE(k);
            CHECK(seg_end(r.path.segs[k]).y >= top - 0.5f);
            CHECK(seg_end(r.path.segs[k]).y <= bottom + 0.5f);
        }
    }
}

TEST_CASE("Overview plan: toolchanger tools each get a continuous route to their nozzle",
          "[system_path][filament_path]") {
    auto d = multi();
    d->unit_count = 1;
    d->unit_x_positions[0] = 200;
    d->unit_topology[0] = 2;
    d->unit_tool_count[0] = 3;
    d->total_tools = 3;
    d->active_tool = 1;
    // Art whose inlet is not the generic nozzle top: each route ends at the art's inlet.
    d->toolhead_style = helix::ToolheadStyle::A4T;
    const PathPlan& plan = plan_of(*d);
    const SysLayout L = compute_sys_layout(*d, AREA);
    REQUIRE(plan.route_count == 3);
    const float nozzle_top =
        (float)helix::ui::toolhead_inlet(d->toolhead_style, L.tools_y, small_tool_scale(*d)).y;
    REQUIRE(nozzle_top != (float)(L.tools_y - small_tool_scale(*d) * 2));
    for (int i = 0; i < 3; i++) {
        CAPTURE(i);
        const Route& r = plan.routes[i];
        CHECK(contiguous(r.path));
        const pg::PathPoint end = seg_end(r.path.segs[r.path.count - 1]);
        CHECK(std::fabs(end.y - nozzle_top) < 0.5f);
        CHECK(r.style[0].filled == (i == plan.active_route));
    }
    REQUIRE(plan.active_route >= 0);
    const pg::PathPoint end = seg_end(
        plan.routes[plan.active_route].path.segs[plan.routes[plan.active_route].path.count - 1]);
    CHECK(std::fabs(end.x - (float)calc_tool_x(1, 3, L.x_off, L.width)) < 0.5f);
}

TEST_CASE("Overview plan: a toolchanger of 64 tools gets a route to every nozzle",
          "[system_path][filament_path]") {
    auto d = multi();
    d->unit_count = 1;
    d->unit_x_positions[0] = 1600;
    d->unit_topology[0] = 2;
    d->unit_tool_count[0] = 64;
    d->total_tools = 64;
    d->active_tool = 63;
    constexpr lv_area_t kWide = {0, 0, 3199, 399};
    static PathPlan plan;
    OverviewBoxes boxes;
    const SysLayout L = compute_sys_layout(*d, kWide);
    plan_overview(*d, L, plan, boxes);
    REQUIRE(plan.route_count == 64);
    REQUIRE(plan.active_route >= 0);
    const Route& last = plan.routes[plan.active_route];
    const pg::PathPoint end = seg_end(last.path.segs[last.path.count - 1]);
    CHECK(std::fabs(end.x - (float)calc_tool_x(63, 64, L.x_off, L.width)) < 0.5f);
}

TEST_CASE("Overview plan: more routes than the router takes, after a plan it routed, all draw",
          "[system_path][filament_path][tube_router]") {
    // 32 tools from one unit, then eight more from a second unit to their right: the first 32
    // routes start and end where they did, and the router takes only 32.
    auto d = multi();
    d->unit_count = 1;
    d->unit_x_positions[0] = 1600;
    d->unit_x_positions[1] = 3000;
    for (int u = 0; u < 2; u++) {
        d->unit_topology[u] = 2;
        d->unit_has_hub_sensor[u] = false;
    }
    d->unit_tool_count[0] = 32;
    d->unit_first_tool[0] = 0;
    d->unit_tool_count[1] = 8;
    d->unit_first_tool[1] = 32;
    d->total_tools = 40;
    d->active_tool = 0;
    constexpr lv_area_t kWide = {0, 0, 3199, 599};
    static PathPlan plan;
    OverviewBoxes boxes;
    plan_overview(*d, compute_sys_layout(*d, kWide), plan, boxes);
    REQUIRE(plan.route_count == 32);
    REQUIRE(d->route_memo.routes_fit);

    d->unit_count = 2;
    OverviewBoxes more;
    plan_overview(*d, compute_sys_layout(*d, kWide), plan, more);
    REQUIRE(plan.route_count == 40);
    int empty = 0;
    for (int i = 0; i < plan.route_count; i++)
        empty += plan.routes[i].path.count <= 0;
    CHECK(empty == 0);
}

// Every head style, so the art heads whose inlet sits below the glyph top
// (Jabberwocky the deepest) are pinned along with the default glyph.
TEST_CASE("Overview plan: toolchanger tubes end at each head style's filament inlet",
          "[system_path][filament_path]") {
    auto d = multi();
    d->unit_count = 1;
    d->unit_x_positions[0] = 200;
    d->unit_topology[0] = 2;
    d->unit_tool_count[0] = 3;
    d->total_tools = 3;
    d->active_tool = 1;
    int below_glyph_top = 0;
    for (int st = (int)helix::ToolheadStyle::DEFAULT; st <= helix::kLastToolheadStyle; ++st) {
        d->toolhead_style = (helix::ToolheadStyle)st;
        CAPTURE(st);
        const PathPlan& plan = plan_of(*d);
        const SysLayout L = compute_sys_layout(*d, AREA);
        const int32_t inlet =
            helix::ui::toolhead_inlet(d->toolhead_style, L.tools_y, small_tool_scale(*d)).y;
        const int32_t glyph_top =
            helix::ui::toolhead_bounds(d->toolhead_style, 0, L.tools_y, small_tool_scale(*d)).top;
        below_glyph_top += inlet > glyph_top;
        if (!helix::ui::toolhead_art_for(d->toolhead_style)) {
            CHECK(inlet == glyph_top);
        }
        REQUIRE(plan.route_count == 3);
        for (int i = 0; i < 3; i++) {
            CAPTURE(i);
            const Route& r = plan.routes[i];
            CHECK(seg_end(r.path.segs[r.path.count - 1]).y == Catch::Approx(inlet));
        }
    }
    CHECK(below_glyph_top > 0);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "Overview canvas: the hub sensor setter records the reading and fills nothing past it",
    "[system_path][filament_path]") {
    lv_obj_t* canvas = ui_system_path_canvas_create(test_screen());
    REQUIRE(canvas != nullptr);
    ui_system_path_canvas_set_unit_count(canvas, 2);
    ui_system_path_canvas_set_unit_x(canvas, 0, 100);
    ui_system_path_canvas_set_unit_x(canvas, 1, 300);
    for (int u = 0; u < 2; u++) {
        ui_system_path_canvas_set_unit_topology(canvas, u, 1);
        ui_system_path_canvas_set_unit_tools(canvas, u, 1, 0);
    }
    ui_system_path_canvas_set_total_tools(canvas, 1);
    ui_system_path_canvas_set_active_unit(canvas, 0);
    ui_system_path_canvas_set_unit_lane(canvas, 1, static_cast<int>(PathSegment::LANE), kOwl);
    const SystemPathData* data = system_path_data(canvas);
    REQUIRE(data != nullptr);
    REQUIRE_FALSE(data->unit_hub_triggered[1]);

    ui_system_path_canvas_set_unit_hub_sensor(canvas, 1, true, true);
    CHECK(data->unit_hub_triggered[1]);
    // The hub reading alone fills nothing past it.
    CHECK(filled_prefix(plan_of(*data).routes[1]).count == 0);

    lv_obj_delete(canvas);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Overview canvas: each toolchanger head is drawn in its own extruder's colors",
                 "[system_path][toolhead-art]") {
    auto& settings = helix::SettingsManager::instance();
    settings.set_toolhead_style(helix::ToolheadStyle::STEALTHBURNER);
    helix::UnitColors blue, green;
    blue.accent = 0x2040FF;
    green.accent = 0x20C040;
    settings.set_toolhead_colors("extruder", blue);
    settings.set_toolhead_colors("extruder1", green);

    lv_obj_t* canvas = ui_system_path_canvas_create(test_screen());
    REQUIRE(canvas != nullptr);
    lv_obj_set_size(canvas, 400, 300);
    ui_system_path_canvas_set_unit_count(canvas, 2);
    ui_system_path_canvas_set_unit_x(canvas, 0, 100);
    ui_system_path_canvas_set_unit_x(canvas, 1, 300);
    for (int u = 0; u < 2; u++) {
        ui_system_path_canvas_set_unit_topology(canvas, u, 2);
        ui_system_path_canvas_set_unit_tools(canvas, u, 1, u);
    }
    ui_system_path_canvas_set_total_tools(canvas, 2);
    // Nozzle 0 is the head on extruder1 and nozzle 1 the one on extruder.
    ui_system_path_canvas_set_tool_extruders(canvas, {"extruder1", "extruder"});
    lv_obj_update_layout(canvas);
    lv_draw_buf_t* snap = lv_snapshot_take(canvas, LV_COLOR_FORMAT_ARGB8888);
    REQUIRE(snap != nullptr);

    int blue_left = 0, green_left = 0, blue_right = 0, green_right = 0;
    for (uint32_t y = 0; y < snap->header.h; ++y) {
        for (uint32_t x = 0; x < snap->header.w; ++x) {
            const uint8_t* p = snap->data + y * snap->header.stride + x * 4;
            if (p[3] < 200)
                continue;
            const bool is_blue = p[0] > 140 && p[1] < 110 && p[2] < 80;
            const bool is_green = p[1] > 120 && p[0] < 100 && p[2] < 80;
            const bool left = x < snap->header.w / 2;
            blue_left += is_blue && left;
            green_left += is_green && left;
            blue_right += is_blue && !left;
            green_right += is_green && !left;
        }
    }
    lv_draw_buf_destroy(snap);
    lv_obj_delete(canvas);
    settings.set_toolhead_colors("extruder", {});
    settings.set_toolhead_colors("extruder1", {});
    settings.set_toolhead_style(helix::ToolheadStyle::AUTO);

    CHECK(green_left > 20);
    CHECK(blue_left == 0);
    CHECK(blue_right > 20);
    CHECK(green_right == 0);
}

// Hubs: a box only where two or more routes enter one nozzle

namespace {

// Three HUB units over two toolheads on a 400x400 frame: units 0 and 1 feed
// toolhead 0 (one shared hub when @p shared, else two hubs of their own) and unit 2
// feeds toolhead 1 alone.
std::unique_ptr<SystemPathData> two_toolheads(bool shared) {
    auto d = multi();
    d->unit_count = 3;
    d->unit_x_positions[0] = 60;
    d->unit_x_positions[1] = 140;
    d->unit_x_positions[2] = 320;
    for (int u = 0; u < 3; u++) {
        d->unit_topology[u] = 1;
        d->unit_tool_count[u] = 1;
        d->unit_has_hub_sensor[u] = false;
        d->unit_first_tool[u] = u == 2 ? 1 : 0;
        d->unit_hub_group[u] = (shared && u < 2) ? 1 : 0;
    }
    d->total_tools = 2;
    d->active_unit = -1;
    d->filament_loaded = false;
    d->filament_segment = PathSegment::NONE;
    d->unit_hub_triggered[0] = false;
    return d;
}

struct Planned {
    SysLayout L;
    PathPlan plan;
    OverviewBoxes boxes;
};

std::unique_ptr<Planned> plan_boxes(const SystemPathData& d) {
    auto p = std::make_unique<Planned>();
    p->L = compute_sys_layout(d, AREA);
    plan_overview(d, p->L, p->plan, p->boxes);
    return p;
}

// Routes whose last segment ends at (x, y).
int routes_ending_at(const PathPlan& plan, float x, float y) {
    int n = 0;
    for (int i = 0; i < plan.route_count; i++) {
        const Route& r = plan.routes[i];
        n += near(seg_end(r.path.segs[r.path.count - 1]), x, y, 0.5f);
    }
    return n;
}

// The route that starts at (x, entry_y), or nullptr.
const Route* route_from(const Planned& p, float x) {
    for (int i = 0; i < p.plan.route_count; i++)
        if (near(seg_start(p.plan.routes[i].path.segs[0]), x, (float)p.L.entry_y, 0.5f))
            return &p.plan.routes[i];
    return nullptr;
}

int hub_boxes(const OverviewBoxes& boxes) {
    int n = 0;
    for (const HubInfo& h : boxes.hubs)
        n += h.valid;
    return n;
}

float nozzle_top_of(const SystemPathData& d, const SysLayout& L) {
    return (float)helix::ui::toolhead_inlet(d.toolhead_style, L.tools_y, small_tool_scale(d)).y;
}

// Some segment of @p r ends on the top edge of @p hub, inside its width.
bool enters_top(const Route& r, const HubInfo& hub) {
    const float top = (float)(hub.mini_hub_y - hub.mini_hub_h / 2);
    for (int k = 0; k < r.path.count; k++) {
        const pg::PathPoint e = seg_end(r.path.segs[k]);
        if (std::fabs(e.y - top) < 0.5f &&
            std::fabs(e.x - (float)hub.hub_x) <= (float)hub.mini_hub_w / 2)
            return true;
    }
    return false;
}

} // namespace

TEST_CASE("Overview plan: the nozzle feed counts the routes into each nozzle",
          "[system_path][hub_groups]") {
    SECTION("several toolheads: a HUB unit feeds its first tool") {
        auto d = two_toolheads(false);
        const NozzleFeed t0 = nozzle_feed(*d, 0);
        CHECK(t0.routes == 2);
        CHECK(t0.junction);
        CHECK_FALSE(t0.buffer);
        const NozzleFeed t1 = nozzle_feed(*d, 1);
        CHECK(t1.routes == 1);
        CHECK_FALSE(t1.junction);

        d->unit_has_buffer[1] = true;
        const NozzleFeed sensed = nozzle_feed(*d, 0);
        CHECK(sensed.buffer);
        CHECK(sensed.buffer_unit == 1);

        d->unit_absent[1] = true;
        CHECK(nozzle_feed(*d, 0).routes == 1);
        CHECK_FALSE(nozzle_feed(*d, 0).junction);
    }
    SECTION("a PARALLEL unit feeds each of its tools, with no hub of its own") {
        auto d = two_toolheads(false);
        d->unit_count = 2;
        d->unit_topology[0] = 2;
        d->unit_tool_count[0] = 2;
        d->unit_first_tool[1] = 1;
        CHECK(nozzle_feed(*d, 0).routes == 1);
        const NozzleFeed t1 = nozzle_feed(*d, 1);
        CHECK(t1.routes == 2);
        CHECK(t1.junction);
    }
    SECTION("a MIXED unit feeds each of its tools once") {
        auto d = two_toolheads(false);
        d->unit_count = 1;
        d->unit_topology[0] = 3;
        d->unit_tool_count[0] = 2;
        CHECK(nozzle_feed(*d, 0).routes == 1);
        CHECK(nozzle_feed(*d, 1).routes == 1);
    }
    SECTION("one toolhead: every present unit feeds it") {
        auto d = multi();
        CHECK(nozzle_feed(*d, 0).routes == 2);
        CHECK(nozzle_feed(*d, 0).junction);
        d->has_buffer = true;
        CHECK(nozzle_feed(*d, 0).buffer);
        CHECK(nozzle_feed(*d, 0).buffer_unit == -1);
        d->unit_count = 1;
        CHECK(nozzle_feed(*d, 0).routes == 1);
        CHECK_FALSE(nozzle_feed(*d, 0).junction);
    }
}

TEST_CASE("Overview plan: a single route into a nozzle draws no hub box",
          "[system_path][filament_path][hub_groups]") {
    SECTION("several toolheads") {
        auto d = two_toolheads(false);
        const auto p = plan_boxes(*d);
        CHECK_FALSE(p->boxes.hubs[1].valid);
        CHECK(p->boxes.hubs[1].buffer_h == 0);
        // Unit 2's route runs unbroken and painted to its nozzle.
        const Route* r = route_from(*p, 320);
        REQUIRE(r != nullptr);
        CHECK(contiguous(r->path));
        const float tool_x = (float)calc_tool_x(1, 2, p->L.x_off, p->L.width);
        CHECK(
            near(seg_end(r->path.segs[r->path.count - 1]), tool_x, nozzle_top_of(*d, p->L), 0.5f));
        for (int k = 0; k < r->path.count; k++) {
            CAPTURE(k);
            CHECK(r->style[k].painted);
        }
    }
    SECTION("one toolhead, one unit") {
        auto d = multi();
        d->unit_count = 1;
        d->unit_x_positions[0] = 200;
        const auto p = plan_boxes(*d);
        CHECK_FALSE(p->boxes.combiner);
        REQUIRE(p->plan.active_route >= 0);
        const Route& r = p->plan.routes[p->plan.active_route];
        CHECK(contiguous(r.path));
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, 315, 0.5f));
        for (int k = 0; k < r.path.count; k++) {
            CAPTURE(k);
            CHECK(r.style[k].painted);
        }
    }
    SECTION("one toolhead, two units: the combiner") {
        CHECK(plan_boxes(*multi())->boxes.combiner);
    }
}

TEST_CASE("Overview plan: two units into one nozzle meet in exactly one hub box",
          "[system_path][filament_path][hub_groups]") {
    // Two hubs of their own, or one shared hub: either way one box.
    const bool shared = GENERATE(false, true);
    CAPTURE(shared);
    auto d = two_toolheads(shared);
    const auto p = plan_boxes(*d);
    REQUIRE(p->plan.dropped == 0);
    CHECK(hub_boxes(p->boxes) == 1);
    const HubInfo& hub = p->boxes.hubs[0];
    REQUIRE(hub.valid);
    const int32_t tool_x = calc_tool_x(0, 2, p->L.x_off, p->L.width);
    CHECK(hub.hub_x == tool_x);
    CHECK(hub.tool_x == tool_x);

    // Both lanes enter its top as continuous routes; one outlet reaches the nozzle.
    for (int u = 0; u < 2; u++) {
        CAPTURE(u);
        const Route* r = route_from(*p, (float)d->unit_x_positions[u]);
        REQUIRE(r != nullptr);
        CHECK(contiguous(r->path));
        CHECK(enters_top(*r, hub));
    }
    CHECK(routes_ending_at(p->plan, (float)tool_x, nozzle_top_of(*d, p->L)) == 1);
    CHECK(p->plan.route_count == 3);
}

TEST_CASE("Overview plan: a direct tool route into a hub's nozzle enters the same box",
          "[system_path][filament_path][hub_groups]") {
    // A PARALLEL unit on tools 0 and 1, and a HUB unit on tool 1.
    auto d = two_toolheads(false);
    d->unit_count = 2;
    d->unit_x_positions[0] = 100;
    d->unit_x_positions[1] = 300;
    d->unit_topology[0] = 2;
    d->unit_tool_count[0] = 2;
    d->unit_first_tool[1] = 1;
    const auto p = plan_boxes(*d);
    CHECK(hub_boxes(p->boxes) == 1);
    CHECK_FALSE(p->boxes.hubs[0].valid);
    const HubInfo& hub = p->boxes.hubs[1];
    REQUIRE(hub.valid);
    int entering = 0;
    for (int i = 0; i < p->plan.route_count; i++)
        entering += enters_top(p->plan.routes[i], hub);
    CHECK(entering == 2);
    const float nozzle_top = nozzle_top_of(*d, p->L);
    CHECK(routes_ending_at(p->plan, (float)calc_tool_x(1, 2, p->L.x_off, p->L.width), nozzle_top) ==
          1);
    CHECK(routes_ending_at(p->plan, (float)calc_tool_x(0, 2, p->L.x_off, p->L.width), nozzle_top) ==
          1);
}

TEST_CASE("Overview plan: a junction's hub with a buffer is one box",
          "[system_path][filament_path][hub_groups]") {
    SECTION("several toolheads") {
        auto d = two_toolheads(false);
        d->unit_has_buffer[0] = true;
        const auto p = plan_boxes(*d);
        const HubInfo& hub = p->boxes.hubs[0];
        REQUIRE(hub.valid);
        CHECK(hub.buffer_in_hub);
        CHECK(hub.buffer_unit == 0);
        CHECK(hub.buffer_h == 0); // no separate buffer box
        CHECK(hub_boxes(p->boxes) == 1);
    }
    SECTION("one toolhead") {
        auto d = multi();
        d->has_buffer = true;
        const auto p = plan_boxes(*d);
        CHECK(p->boxes.combiner);
        CHECK(p->boxes.combiner_buffer);
    }
}

TEST_CASE("Overview plan: a buffer on a single route stays an inline box with no hub",
          "[system_path][filament_path][hub_groups]") {
    SECTION("several toolheads") {
        auto d = two_toolheads(false);
        d->unit_has_buffer[2] = true;
        const auto p = plan_boxes(*d);
        const HubInfo& line = p->boxes.hubs[1];
        CHECK_FALSE(line.valid);
        CHECK_FALSE(line.buffer_in_hub);
        REQUIRE(line.buffer_h > 0);
        CHECK(line.buffer_unit == 2);
        const int32_t tool_x = calc_tool_x(1, 2, p->L.x_off, p->L.width);
        CHECK(line.hub_x == tool_x);
        CHECK(line.buffer_y - line.buffer_h / 2 > p->L.merge_y);
        CHECK(line.buffer_y + line.buffer_h / 2 < nozzle_top_of(*d, p->L));
        // The route passes through the buffer on its way down.
        const Route* r = route_from(*p, 320);
        REQUIRE(r != nullptr);
        bool through = false;
        for (int k = 0; k < r->path.count; k++) {
            const pg::PathPoint a = seg_start(r->path.segs[k]);
            const pg::PathPoint b = seg_end(r->path.segs[k]);
            through |= std::fabs(a.x - (float)tool_x) < 0.5f &&
                       std::fabs(b.x - (float)tool_x) < 0.5f && a.y <= (float)line.buffer_y &&
                       b.y >= (float)line.buffer_y;
        }
        CHECK(through);
        // The junction on tool 0 has none.
        CHECK_FALSE(p->boxes.hubs[0].buffer_in_hub);
    }
    SECTION("one toolhead, one unit") {
        auto d = multi();
        d->unit_count = 1;
        d->has_buffer = true;
        const auto p = plan_boxes(*d);
        CHECK_FALSE(p->boxes.combiner);
        CHECK_FALSE(p->boxes.combiner_buffer);
    }
}

TEST_CASE("Overview plan: several toolheads' tubes carry no hub-sensor bands",
          "[system_path][filament_path][hub_groups]") {
    // A junction's hubs and a lone hub all sense filament; the overview still shows plain
    // tubes, the sensors' detail staying on the unit pages.
    auto d = two_toolheads(false);
    for (int u = 0; u < 3; u++) {
        d->unit_has_hub_sensor[u] = true;
        d->unit_hub_triggered[u] = true;
    }
    const auto p = plan_boxes(*d);
    CHECK(p->plan.band_count == 0);
    const Route* lone = route_from(*p, 320);
    REQUIRE(lone != nullptr);
    CHECK(contiguous(lone->path));
}

TEST_CASE("Overview plan: a MIXED unit alone on its hub tool draws no box",
          "[system_path][filament_path]") {
    auto d = multi();
    d->unit_count = 1;
    d->unit_x_positions[0] = 200;
    d->unit_topology[0] = 3;
    d->unit_tool_count[0] = 3;
    d->total_tools = 3;
    d->active_tool = 2;
    d->unit_has_hub_sensor[0] = true;
    const auto p = plan_boxes(*d);
    CHECK(hub_boxes(p->boxes) == 0);
    const int32_t tool_x = calc_tool_x(2, 3, p->L.x_off, p->L.width);
    REQUIRE(p->plan.active_route >= 0);
    const Route& r = p->plan.routes[p->plan.active_route];
    CHECK(contiguous(r.path));
    CHECK(
        near(seg_end(r.path.segs[r.path.count - 1]), (float)tool_x, nozzle_top_of(*d, p->L), 0.5f));
}

TEST_CASE("Overview plan: the active unit at a junction carries the outlet",
          "[system_path][filament_path][hub_groups]") {
    auto d = two_toolheads(false);
    d->active_unit = 1;
    d->active_tool = 0;
    d->filament_loaded = true;
    d->filament_segment = PathSegment::NOZZLE;
    const auto p = plan_boxes(*d);
    REQUIRE(p->plan.active_route >= 0);
    const Route& r = p->plan.routes[p->plan.active_route];
    CHECK(near(seg_start(r.path.segs[0]), 140, (float)p->L.entry_y, 0.5f));
    CHECK(near(seg_end(r.path.segs[r.path.count - 1]),
               (float)calc_tool_x(0, 2, p->L.x_off, p->L.width), nozzle_top_of(*d, p->L), 0.5f));
    // The box tints toward the filament passing through it.
    CHECK_FALSE(lv_color_eq(p->boxes.hubs[0].hub_bg_color, d->color_hub_bg));
    const auto idle = plan_boxes(*two_toolheads(false));
    CHECK(lv_color_eq(idle->boxes.hubs[0].hub_bg_color, d->color_hub_bg));
}

TEST_CASE("Overview plan: a lone route is the same polyline whatever its neighbors share",
          "[system_path][filament_path][hub_groups]") {
    auto grouped = two_toolheads(true);
    auto alone = two_toolheads(false);
    const auto g = plan_boxes(*grouped);
    const auto a = plan_boxes(*alone);
    const Route* rg = route_from(*g, 320);
    const Route* ra = route_from(*a, 320);
    REQUIRE((rg && ra));
    REQUIRE(rg->path.count == ra->path.count);
    for (int k = 0; k < rg->path.count; k++) {
        const pg::PathPoint e = seg_end(ra->path.segs[k]);
        CHECK(near(seg_end(rg->path.segs[k]), e.x, e.y, 0.01f));
    }
}

namespace {

// @p count HUB units over two toolheads on a 400x400 frame: the first
// @p first_group_size share a hub on toolhead 0 and the rest share one on
// toolhead 1, each with a buffer. Every card center lies far beyond the canvas
// width, as when the card row has scrolled them all out of view.
std::unique_ptr<SystemPathData> scrolled_off_fleet(int count, int first_group_size) {
    auto d = multi();
    d->unit_count = count;
    d->total_tools = 2;
    d->active_unit = -1;
    d->filament_loaded = false;
    d->filament_segment = PathSegment::NONE;
    for (int u = 0; u < count && u < SystemPathData::kMaxUnits; u++) {
        const bool first = u < first_group_size;
        d->unit_x_positions[u] = 1000 + 150 * u;
        d->unit_topology[u] = 1;
        d->unit_tool_count[u] = 1;
        d->unit_has_hub_sensor[u] = false;
        d->unit_hub_triggered[u] = false;
        d->unit_first_tool[u] = first ? 0 : 1;
        d->unit_hub_group[u] = first ? 1 : 2;
        d->unit_has_buffer[u] = true;
    }
    return d;
}

} // namespace

TEST_CASE("Overview plan: units all scrolled off share one tube per head under a chip, no box",
          "[system_path][filament_path][hub_groups]") {
    // The second group's units are the last cards of the row: four units split
    // 2 + 2, and twelve split 10 + 2.
    const auto [count, split] = GENERATE(std::pair<int, int>{4, 2}, std::pair<int, int>{12, 10});
    CAPTURE(count, split);
    auto d = scrolled_off_fleet(count, split);
    REQUIRE(count <= SystemPathData::kMaxUnits);
    const auto p = plan_boxes(*d);
    REQUIRE(p->plan.dropped == 0);
    const float nozzle_top = nozzle_top_of(*d, p->L);

    // One tube enters each head, so no HUB box stands on it: the merge is off-screen.
    // The tube runs on to its nozzle, past its buffer's box.
    CHECK(hub_boxes(p->boxes) == 0);
    CHECK(p->plan.route_count == 2);
    for (int tool : {0, 1}) {
        CAPTURE(tool);
        const HubInfo& h = p->boxes.hubs[tool];
        CHECK(h.buffer_h > 0);
        const float tool_x = (float)calc_tool_x(tool, 2, p->L.x_off, p->L.width);
        CHECK(routes_ending_at(p->plan, tool_x, nozzle_top) == 1);
    }

    // Both tubes enter from the right edge under one chip counting every unit past it,
    // their stems a pitch apart and inside its span.
    const ParkedChip& chip = p->boxes.parked[1];
    CHECK_FALSE(p->boxes.parked[0].present);
    REQUIRE(chip.present);
    CHECK(chip.units == count);
    std::vector<float> stems;
    for (int i = 0; i < p->plan.route_count; i++) {
        const Route& r = p->plan.routes[i];
        CHECK(contiguous(r.path));
        stems.push_back(seg_start(r.path.segs[0]).x);
    }
    std::sort(stems.begin(), stems.end());
    CHECK(stems.front() >= (float)chip.stem_lo - 0.5f);
    CHECK(stems.back() <= (float)chip.stem_hi + 0.5f);
    for (size_t i = 1; i < stems.size(); i++)
        CHECK(stems[i] - stems[i - 1] >= (float)(d->tube_gauge + helix::ui::kHaloWidthExtra));
}

TEST_CASE("Overview plan: units scrolled off an edge share one tube per destination",
          "[system_path][filament_path][hub_groups]") {
    SECTION("several toolheads: the active parked unit's tube is the one drawn") {
        // Units 0-2 on the canvas and 3-9 past its right edge share toolhead 0's hub;
        // units 10 and 11, also past the right edge, share toolhead 1's.
        auto d = scrolled_off_fleet(12, 10);
        for (int u = 0; u < 3; u++)
            d->unit_x_positions[u] = 60 + 80 * u;
        d->active_unit = 7;
        d->filament_loaded = true;
        d->filament_segment = PathSegment::NOZZLE;
        const auto p = plan_boxes(*d);
        REQUIRE(p->plan.dropped == 0);
        int into[2] = {0, 0};
        for (int i = 0; i < p->plan.route_count; i++)
            for (int t : {0, 1})
                into[t] += enters_top(p->plan.routes[i], p->boxes.hubs[t]);
        CHECK(into[0] == 4);
        CHECK_FALSE(p->boxes.hubs[1].valid);
        // The chip over the parked tubes keeps clear of the visible cards' tubes.
        const ParkedChip& chip = p->boxes.parked[1];
        REQUIRE(chip.present);
        for (int u = 0; u < 3; u++)
            CHECK(chip.room_lo >=
                  p->L.x_off + d->unit_x_positions[u] + d->tube_gauge + helix::ui::kHaloWidthExtra);
        CHECK(chip.stem_lo >= chip.room_lo);
        CHECK(p->plan.route_count == 5);
        REQUIRE(p->plan.active_route >= 0);
        const Route& active = p->plan.routes[p->plan.active_route];
        CHECK(seg_start(active.path.segs[0]).x > (float)(p->L.x_off + p->L.width / 2));
    }
    SECTION("one toolhead: one line from each edge with units past it") {
        auto d = multi();
        d->unit_count = 6;
        const int32_t xs[] = {-300, -150, 120, 280, 700, 900};
        for (int u = 0; u < 6; u++) {
            d->unit_x_positions[u] = xs[u];
            d->unit_topology[u] = 1;
            d->unit_tool_count[u] = 1;
        }
        d->active_unit = 5;
        const auto p = plan_boxes(*d);
        REQUIRE(p->plan.dropped == 0);
        std::vector<float> starts;
        for (int i = 0; i < p->plan.route_count; i++) {
            const pg::PathPoint s0 = seg_start(p->plan.routes[i].path.segs[0]);
            if (std::fabs(s0.y - (float)p->L.entry_y) < 0.5f)
                starts.push_back(s0.x);
        }
        CHECK(starts.size() == 4);
        REQUIRE(p->plan.active_route >= 0);
        CHECK(seg_start(p->plan.routes[p->plan.active_route].path.segs[0]).x > 300.0f);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "Overview canvas: the buffer setters carry position and severity",
                 "[system_path][filament_path][hub_groups]") {
    lv_obj_t* canvas = ui_system_path_canvas_create(lv_screen_active());
    REQUIRE(canvas != nullptr);
    const SystemPathData* data = system_path_data(canvas);
    REQUIRE(data != nullptr);

    helix::ui::ui_system_path_canvas_set_buffer(canvas, true, 2, 0.8f);
    CHECK(data->has_buffer);
    CHECK(data->buffer_fault == 2);
    CHECK(data->buffer_position == 0.8f);
    helix::ui::ui_system_path_canvas_set_buffer(canvas, false, 0, 0.0f);
    CHECK_FALSE(data->has_buffer);

    helix::ui::ui_system_path_canvas_set_unit_hub(canvas, 3, 2, true, 1, -0.5f);
    CHECK(data->unit_hub_group[3] == 2);
    CHECK(data->unit_has_buffer[3]);
    CHECK(data->unit_buffer_fault[3] == 1);
    CHECK(data->unit_buffer_position[3] == -0.5f);
    CHECK_FALSE(data->unit_has_buffer[2]);
    lv_obj_delete(canvas);
}

// The junction row: hub boxes never overlap each other or a direct drop.

namespace {

// A HUB unit feeding toolhead `tool`.
void hub_unit(SystemPathData& d, int u, int tool, int32_t stem_x) {
    d.unit_x_positions[u] = stem_x;
    d.unit_topology[u] = 1;
    d.unit_tool_count[u] = 1;
    d.unit_first_tool[u] = tool;
}

std::unique_ptr<SystemPathData> hub_row_data(int units, int tools) {
    auto d = multi();
    d->unit_count = units;
    d->total_tools = tools;
    d->active_unit = -1;
    d->filament_loaded = false;
    d->hub_width = 70;
    d->tube_gauge = 5;
    return d;
}

struct HubRowPlan {
    SysLayout L;
    PathPlan plan;
    OverviewBoxes boxes;
};

std::unique_ptr<HubRowPlan> plan_hub_row(const SystemPathData& d, int32_t width) {
    auto out = std::make_unique<HubRowPlan>();
    const lv_area_t area = {0, 0, width - 1, 399};
    out->L = compute_sys_layout(d, area);
    plan_overview(d, out->L, out->plan, out->boxes);
    return out;
}

// The StealthChanger overview: an ACE straight to T0-T3, then hub units on T4,
// T5 and (two of them) T6.
std::unique_ptr<SystemPathData> stealth_row() {
    auto d = hub_row_data(5, 7);
    d->unit_x_positions[0] = 60;
    d->unit_topology[0] = 2;
    d->unit_tool_count[0] = 4;
    d->unit_first_tool[0] = 0;
    hub_unit(*d, 1, 4, 200);
    hub_unit(*d, 2, 5, 330);
    hub_unit(*d, 3, 6, 460);
    hub_unit(*d, 4, 6, 560);
    return d;
}

int32_t box_left(const HubInfo& h) {
    return h.hub_x - h.mini_hub_w / 2;
}
int32_t box_right(const HubInfo& h) {
    return h.hub_x + h.mini_hub_w / 2;
}

// Every drawn hub box lies inside the canvas, @p gap clear of the next.
void check_row_clear(const SystemPathData& d, const HubRowPlan& p) {
    const int32_t gap = LV_MAX(4, d.tube_gauge);
    const HubInfo* prev = nullptr;
    for (int t = 0; t < SystemPathData::kMaxTools; ++t) {
        const HubInfo& h = p.boxes.hubs[t];
        if (!h.valid)
            continue;
        CAPTURE(t);
        CHECK(box_left(h) >= p.L.x_off);
        CHECK(box_right(h) <= p.L.x_off + p.L.width);
        if (prev)
            CHECK(box_left(h) - box_right(*prev) >= gap);
        prev = &h;
    }
}

} // namespace

namespace {
// A painted straight piece of @p plan's tubes that runs level across more than a tube.
bool has_level_run(const PathPlan& plan, int32_t gauge) {
    for (int i = 0; i < plan.route_count; i++) {
        const Route& r = plan.routes[i];
        for (int k = 0; k < r.path.count; k++) {
            const pg::PathSeg& s = r.path.segs[k];
            if (s.type == pg::PathSeg::LINE && r.style[k].painted &&
                std::fabs(s.p1.y - s.p0.y) < 1.0f && std::fabs(s.p1.x - s.p0.x) >= 2.0f * gauge)
                return true;
        }
    }
    return false;
}
} // namespace

TEST_CASE("Overview plan: the lean shortfall is the height that lets level tubes lean",
          "[system_path][filament_path][hub_groups]") {
    // Four units across the canvas into one head: a short canvas leaves their tubes
    // level, and one the shortfall taller lets them lean.
    auto d = hub_row_data(4, 2);
    for (int u = 0; u < 4; u++)
        hub_unit(*d, u, 0, 60 + 90 * u);
    const lv_area_t short_area = {0, 0, 399, 109};
    const int32_t need = overview_lean_shortfall(*d, short_area);
    REQUIRE(need > 0);
    PathPlan plan;
    OverviewBoxes boxes;
    plan_overview(*d, compute_sys_layout(*d, short_area), plan, boxes);
    CHECK(has_level_run(plan, d->tube_gauge));

    const lv_area_t tall_area = {0, 0, 399, 109 + need};
    CHECK(overview_lean_shortfall(*d, tall_area) <= 0);
    plan_overview(*d, compute_sys_layout(*d, tall_area), plan, boxes);
    CHECK_FALSE(has_level_run(plan, d->tube_gauge));
}

namespace {
// Every route of @p a runs through the same points as the route at its index in @p b.
bool same_routes(const PathPlan& a, const PathPlan& b) {
    if (a.route_count != b.route_count)
        return false;
    for (int i = 0; i < a.route_count; i++) {
        const pg::FilamentPath& pa = a.routes[i].path;
        const pg::FilamentPath& pb = b.routes[i].path;
        if (pa.count != pb.count)
            return false;
        for (int k = 0; k < pa.count; k++) {
            const pg::PathPoint s = seg_start(pb.segs[k]), e = seg_end(pb.segs[k]);
            if (!near(seg_start(pa.segs[k]), s.x, s.y) || !near(seg_end(pa.segs[k]), e.x, e.y))
                return false;
        }
    }
    return true;
}
} // namespace

TEST_CASE("Overview plan: the router runs once per set of route ends",
          "[system_path][hub_groups][tube_router]") {
    // Four units across the canvas into two heads: every draw plans the same routes.
    auto d = hub_row_data(4, 2);
    for (int u = 0; u < 4; u++)
        hub_unit(*d, u, u / 2, 60 + 90 * u);
    const lv_area_t area = {0, 0, 399, 199};
    auto plan = std::make_unique<PathPlan>();
    OverviewBoxes boxes;
    plan_overview(*d, compute_sys_layout(*d, area), *plan, boxes);
    REQUIRE(d->route_memo.searches == 1);

    SECTION("a repeated draw reuses the routing, and draws what a fresh route draws") {
        plan_overview(*d, compute_sys_layout(*d, area), *plan, boxes);
        plan_overview(*d, compute_sys_layout(*d, area), *plan, boxes);
        CHECK(d->route_memo.searches == 1);
        auto cold = std::make_unique<SystemPathData>(*d);
        cold->route_memo = {};
        auto cold_plan = std::make_unique<PathPlan>();
        plan_overview(*cold, compute_sys_layout(*cold, area), *cold_plan, boxes);
        CHECK(same_routes(*plan, *cold_plan));
    }
    SECTION("a unit's stem moving routes again") {
        d->unit_x_positions[1] += 12;
        plan_overview(*d, compute_sys_layout(*d, area), *plan, boxes);
        CHECK(d->route_memo.searches == 2);
    }
    SECTION("a taller canvas routes again") {
        const lv_area_t taller = {0, 0, 399, 259};
        plan_overview(*d, compute_sys_layout(*d, taller), *plan, boxes);
        CHECK(d->route_memo.searches == 2);
    }
    SECTION("the lean shortfall searches once per canvas size, and answers as a fresh one") {
        overview_lean_shortfall(*d, area);
        const int32_t kept = overview_lean_shortfall(*d, area);
        CHECK(d->route_memo.searches == 2);
        auto cold = std::make_unique<SystemPathData>(*d);
        cold->route_memo = {};
        CHECK(overview_lean_shortfall(*cold, area) == kept);
        const lv_area_t taller = {0, 0, 399, 259};
        overview_lean_shortfall(*d, taller);
        CHECK(d->route_memo.searches == 3);
    }
}

TEST_CASE("Overview plan: the StealthChanger row has one hub, where two units meet",
          "[system_path][hub_row]") {
    auto d = stealth_row();
    auto p = plan_hub_row(*d, 580);
    CHECK(hub_boxes(p->boxes) == 1);
    const HubInfo& hub = p->boxes.hubs[6];
    REQUIRE(hub.valid);
    check_row_clear(*d, *p);
    // It covers no other tool's vertical drop.
    for (int t = 0; t < 6; ++t) {
        const int32_t tx = calc_tool_x(t, 7, p->L.x_off, p->L.width);
        CAPTURE(t);
        CHECK((tx < box_left(hub) || tx > box_right(hub)));
    }
    int entering = 0;
    for (int r = 0; r < p->plan.route_count; ++r)
        entering += enters_top(p->plan.routes[r], hub);
    CHECK(entering == 2);
}

TEST_CASE("Overview plan: a crowded junction row narrows its boxes, never below their lanes",
          "[system_path][hub_row]") {
    // Eight toolheads, two hub units on each.
    auto d = hub_row_data(16, 8);
    for (int u = 0; u < 16; ++u)
        hub_unit(*d, u, u / 2, 20 + u * 20);
    const int32_t lanes_w = 2 * 8 + 2 * (d->tube_gauge + helix::ui::kHaloWidthExtra + 2);

    auto roomy = plan_hub_row(*d, 1200);
    check_row_clear(*d, *roomy);
    for (int t = 0; t < 8; ++t) {
        CAPTURE(t);
        const HubInfo& h = roomy->boxes.hubs[t];
        REQUIRE(h.valid);
        CHECK(h.hub_x == h.tool_x);
        CHECK(h.mini_hub_w == LV_MAX(d->hub_width * 2 / 3, lanes_w));
        CHECK_FALSE(h.short_label);
    }

    auto tight = plan_hub_row(*d, 400);
    check_row_clear(*d, *tight);
    for (int t = 0; t < 8; ++t) {
        CAPTURE(t);
        const HubInfo& h = tight->boxes.hubs[t];
        REQUIRE(h.valid);
        CHECK(h.mini_hub_w < roomy->boxes.hubs[t].mini_hub_w);
        CHECK(h.mini_hub_w >= lanes_w);
        CHECK(h.short_label);
    }
}

// Route spacing: on the rigs the mocks model, no two routes cross or run closer
// than a haloed tube's width, except where they deliberately meet inside a box.

namespace {

struct MockUnit {
    int32_t x;
    int topology, tool_count, first_tool;
};

// The overview canvas as the panel fills it for a mock: card centers, tools,
// the theme's sizes at that breakpoint, unit 0 active on tool 0.
std::unique_ptr<SystemPathData> mock_rig(std::initializer_list<MockUnit> units, int tools,
                                         bool micro) {
    auto d = multi();
    d->unit_count = (int)units.size();
    int u = 0;
    for (const MockUnit& m : units) {
        d->unit_x_positions[u] = m.x;
        d->unit_topology[u] = m.topology;
        d->unit_tool_count[u] = m.tool_count;
        d->unit_first_tool[u] = m.first_tool;
        d->unit_has_hub_sensor[u] = m.topology == 1;
        d->unit_hub_triggered[u] = false;
        ++u;
    }
    d->total_tools = tools;
    d->active_unit = 0;
    d->active_tool = 0;
    d->hub_width = 70;
    d->tube_gauge = 5;
    // The breakpoint's own sizes: extruder scale, space_xs, and the line height
    // of font_small (noto_sans_light_10 at 480x272, _12 at 800x480).
    d->extruder_scale = micro ? 8 : 10;
    d->space_xs = micro ? 2 : 4;
    d->label_line_h = micro ? 15 : 18;
    d->toolhead_style = helix::ToolheadStyle::DEFAULT;
    return d;
}

struct Rig {
    const char* name;
    std::unique_ptr<SystemPathData> data;
    lv_area_t area;
};

constexpr lv_area_t kPanel800 = {0, 0, 429, 283};   // the canvas at 800x480
constexpr lv_area_t kPanelMicro = {0, 0, 284, 148}; // the canvas at 480x272

// Card centers at 800x480 sit 110 px apart, at 480x272 86 px apart.
std::vector<Rig> mock_rigs() {
    std::vector<Rig> rigs;
    for (const bool micro : {false, true}) {
        const int32_t x0 = micro ? 39 : 49, pitch = micro ? 86 : 110;
        const lv_area_t area = micro ? kPanelMicro : kPanel800;
        auto at = [&](int card) { return x0 + pitch * card; };
        rigs.push_back({micro ? "afc_direct micro" : "afc_direct",
                        mock_rig({{at(0), 1, 1, 0},
                                  {at(1), 2, 1, 1},
                                  {at(2), 1, 1, 2},
                                  {at(3), 1, 1, 2},
                                  {at(4), 1, 1, 3},
                                  {at(5), 1, 1, 3}},
                                 4, micro),
                        area});
        rigs.push_back(
            {micro ? "multi micro" : "multi",
             mock_rig({{micro ? 80 : 99, 1, 1, 0}, {micro ? 230 : 309, 1, 1, 0}}, 1, micro), area});
        rigs.push_back({micro ? "mixed micro" : "mixed",
                        mock_rig({{micro ? 55 : 68, 2, 4, 0},
                                  {micro ? 170 : 215, 1, 1, 4},
                                  {micro ? 285 : 361, 1, 1, 5}},
                                 6, micro),
                        area});
        rigs.push_back({micro ? "stealth micro" : "stealth",
                        mock_rig({{at(0), 2, 4, 0},
                                  {at(1), 1, 1, 4},
                                  {at(2), 1, 1, 5},
                                  {at(3), 1, 1, 6},
                                  {at(4), 1, 1, 6}},
                                 7, micro),
                        area});
        rigs.push_back({micro ? "torture micro" : "torture",
                        mock_rig({{at(0), 1, 1, 0},
                                  {at(2), 2, 2, 1},
                                  {at(3), 1, 1, 3},
                                  {at(4), 1, 1, 3},
                                  {at(1), 1, 1, 0}},
                                 4, micro),
                        area});
        rigs.push_back(
            {micro ? "single micro" : "single", mock_rig({{at(1), 1, 1, 0}}, 1, micro), area});
    }
    return rigs;
}

// A route's painted centerline, sampled about every pixel.
std::vector<pg::PathPoint> sample_route(const Route& r) {
    std::vector<pg::PathPoint> pts;
    for (int k = 0; k < r.path.count; k++) {
        if (!r.style[k].painted)
            continue;
        const pg::PathSeg& s = r.path.segs[k];
        float len = s.type == pg::PathSeg::LINE ? std::hypot(s.p1.x - s.p0.x, s.p1.y - s.p0.y)
                                                : std::fabs(s.sweep) * s.radius;
        const int steps = LV_MAX(1, (int)std::ceil(len));
        for (int i = 0; i <= steps; i++) {
            const float t = (float)i / (float)steps;
            if (s.type == pg::PathSeg::LINE) {
                pts.push_back({s.p0.x + (s.p1.x - s.p0.x) * t, s.p0.y + (s.p1.y - s.p0.y) * t});
            } else {
                const float a = s.start_angle + s.sweep * t;
                pts.push_back(
                    {s.center.x + s.radius * std::cos(a), s.center.y + s.radius * std::sin(a)});
            }
        }
    }
    return pts;
}

struct Box {
    float x1, y1, x2, y2;
    bool contains(pg::PathPoint p, float pad) const {
        return p.x >= x1 - pad && p.x <= x2 + pad && p.y >= y1 - pad && p.y <= y2 + pad;
    }
};

// Where routes meet on purpose: inside a hub box, and at a nozzle.
std::vector<Box> meeting_places(const SystemPathData& d, const SysLayout& L,
                                const OverviewBoxes& boxes, const PathPlan& plan) {
    std::vector<Box> out;
    for (const HubInfo& h : boxes.hubs)
        if (h.valid)
            out.push_back(
                {(float)(h.hub_x - h.mini_hub_w / 2), (float)(h.mini_hub_y - h.mini_hub_h / 2),
                 (float)(h.hub_x + h.mini_hub_w / 2), (float)(h.mini_hub_y + h.mini_hub_h / 2)});
    if (boxes.combiner) {
        out.push_back({(float)(L.center_x - d.hub_width / 2), (float)(L.hub_y - L.hub_h / 2),
                       (float)(L.center_x + d.hub_width / 2), (float)(L.hub_y + L.hub_h / 2)});
        // The units' lines share one bus into the combiner: from the row they merge at down to
        // the combiner, between the outermost lines leaving the units.
        float lo = 1e9f, hi = -1e9f;
        for (int i = 0; i < plan.route_count; i++) {
            if (plan.routes[i].path.count == 0)
                continue;
            const pg::PathPoint a = seg_start(plan.routes[i].path.segs[0]);
            if (std::fabs(a.y - (float)L.entry_y) > 0.5f)
                continue;
            lo = std::min(lo, a.x);
            hi = std::max(hi, a.x);
        }
        if (lo <= hi)
            out.push_back({lo, (float)L.merge_y, hi, (float)(L.hub_y - L.hub_h / 2)});
    }
    return out;
}

struct Clash {
    int a, b;
    float distance;
    pg::PathPoint at;
};

// Every pair of routes whose painted centerlines come closer than @p min_gap
// outside the meeting places, with the closest point.
std::vector<Clash> route_clashes(const PathPlan& plan, const std::vector<Box>& meet,
                                 float min_gap) {
    std::vector<std::vector<pg::PathPoint>> pts(plan.route_count);
    for (int i = 0; i < plan.route_count; i++)
        pts[i] = sample_route(plan.routes[i]);
    auto excluded = [&](pg::PathPoint p) {
        for (const Box& b : meet)
            if (b.contains(p, min_gap))
                return true;
        return false;
    };
    std::vector<Clash> out;
    for (int a = 0; a < plan.route_count; a++)
        for (int b = a + 1; b < plan.route_count; b++) {
            Clash c{a, b, 1e9f, {}};
            for (const pg::PathPoint& p : pts[a]) {
                if (excluded(p))
                    continue;
                for (const pg::PathPoint& q : pts[b]) {
                    const float dist = std::hypot(p.x - q.x, p.y - q.y);
                    if (dist < c.distance && !excluded(q))
                        c = {a, b, dist, p};
                }
            }
            if (c.distance < min_gap)
                out.push_back(c);
        }
    return out;
}

} // namespace

TEST_CASE("Overview plan: routes on the mock rigs keep apart outside their boxes",
          "[system_path][route_spacing]") {
    for (const Rig& rig : mock_rigs()) {
        CAPTURE(rig.name);
        const SystemPathData& d = *rig.data;
        const SysLayout L = compute_sys_layout(d, rig.area);
        PathPlan plan;
        OverviewBoxes boxes;
        plan_overview(d, L, plan, boxes);
        REQUIRE(plan.dropped == 0);
        const float min_gap = (float)(d.tube_gauge + helix::ui::kHaloWidthExtra);
        for (const Clash& c : route_clashes(plan, meeting_places(d, L, boxes, plan), min_gap)) {
            const pg::PathPoint sa = seg_start(plan.routes[c.a].path.segs[0]);
            const pg::PathPoint sb = seg_start(plan.routes[c.b].path.segs[0]);
            UNSCOPED_INFO(rig.name << ": routes from x=" << sa.x << " and x=" << sb.x << " come "
                                   << c.distance << " px apart at (" << c.at.x << ", " << c.at.y
                                   << ")");
            CHECK(c.distance >= min_gap);
        }
    }
}

// Every head shape: a taller or squatter head leaves the boxes over it a different room.
TEST_CASE("Overview plan: every labelled box on the mock rigs is tall enough for its label",
          "[system_path][route_spacing]") {
    helix::test::SampleChecks samples;
    size_t checks = 0;
    for (int style = 0; style <= helix::kLastToolheadStyle; ++style) {
        for (const Rig& rig : mock_rigs()) {
            SystemPathData& d = *rig.data;
            d.toolhead_style = static_cast<helix::ToolheadStyle>(style);
            // A buffer on the last unit and on the trunk, so buffer boxes are judged too.
            d.has_buffer = true;
            d.unit_has_buffer[d.unit_count - 1] = true;
            const SysLayout L = compute_sys_layout(d, rig.area);
            PathPlan plan;
            OverviewBoxes boxes;
            plan_overview(d, L, plan, boxes);
            const std::string label = std::string(rig.name) + " style " + std::to_string(style);
            for (const HubInfo& h : boxes.hubs) {
                // Each rig has the room to label its boxes.
                SAMPLE_CHECK(samples, h.labeled, label);
                ++checks;
                if (h.valid) {
                    SAMPLE_CHECK(samples, h.mini_hub_h >= d.label_line_h, label);
                    ++checks;
                }
                if (h.buffer_h > 0) {
                    SAMPLE_CHECK(samples, h.buffer_h >= d.label_line_h, label);
                    ++checks;
                }
            }
            if (boxes.combiner) {
                SAMPLE_CHECK(samples, boxes.combiner_labeled, label);
                SAMPLE_CHECK(samples, L.hub_h >= d.label_line_h, label);
                checks += 2;
            }
            // The trunk carries its own box only where no combiner carries the buffer.
            if (!L.multi_tool && !boxes.combiner_buffer) {
                const TrunkBuffer b = trunk_buffer(d, L);
                SAMPLE_CHECK(samples, b.labeled, label);
                SAMPLE_CHECK(samples, b.h >= d.label_line_h, label);
                checks += 2;
            }
        }
    }
    REQUIRE(checks > 0);
    samples.done(checks);
}

TEST_CASE("Overview plan: a box too short for its label and without room to grow has none",
          "[system_path]") {
    auto d = two_toolheads(false);
    d->label_line_h = 400; // taller than the whole canvas
    const auto p = plan_boxes(*d);
    const HubInfo& hub = p->boxes.hubs[0];
    REQUIRE(hub.valid);
    CHECK_FALSE(hub.labeled);
    CHECK(hub.mini_hub_h < 400);

    auto single = multi();
    single->label_line_h = 400;
    const auto q = plan_boxes(*single);
    CHECK(q->boxes.combiner);
    CHECK_FALSE(q->boxes.combiner_labeled);
}

namespace {

// The two ends of a band's drawn bar, across its tube.
std::pair<pg::PathPoint, pg::PathPoint> band_ends(const SensorBand& b, int32_t gauge) {
    const float half = (float)(gauge + kBandExtra) / 2.0f;
    const pg::PathPoint n{-b.tangent.y, b.tangent.x};
    return {{b.at.x - n.x * half, b.at.y - n.y * half}, {b.at.x + n.x * half, b.at.y + n.y * half}};
}

// Distance from @p p to the rectangle @p b (0 inside).
float distance_to_box(pg::PathPoint p, const Box& b) {
    const float dx = LV_MAX(LV_MAX(b.x1 - p.x, 0.0f), p.x - b.x2);
    const float dy = LV_MAX(LV_MAX(b.y1 - p.y, 0.0f), p.y - b.y2);
    return std::hypot(dx, dy);
}

} // namespace

TEST_CASE("Overview plan: sensor bands on the mock rigs clear boxes and other lines",
          "[system_path][route_spacing]") {
    int checked = 0;
    for (const Rig& rig : mock_rigs()) {
        CAPTURE(rig.name);
        // A hub sensor's band sits on its hub box, so only the toolhead sensor
        // puts a band where the clearance applies.
        SystemPathData d = *rig.data;
        d.has_toolhead_sensor = true;
        const SysLayout L = compute_sys_layout(d, rig.area);
        PathPlan plan;
        OverviewBoxes boxes;
        plan_overview(d, L, plan, boxes);
        const std::vector<Box> meet = meeting_places(d, L, boxes, plan);
        // A tube keeps half its haloed width plus half the box gap from a box;
        // a band keeps the same from its drawn end.
        const float box_gap = (float)LV_MAX(4, d.tube_gauge) / 2.0f;
        const float tube_half = (float)(d.tube_gauge + helix::ui::kHaloWidthExtra) / 2.0f;
        std::vector<std::vector<pg::PathPoint>> pts(plan.route_count);
        for (int i = 0; i < plan.route_count; i++)
            pts[i] = sample_route(plan.routes[i]);
        for (int k = 0; k < plan.band_count; k++) {
            const SensorBand& band = plan.bands[k];
            if (band.on_box_edge)
                continue; // painted over its box on purpose
            CAPTURE(k, band.at.x, band.at.y);
            ++checked;
            const auto [e1, e2] = band_ends(band, d.tube_gauge);
            for (const Box& b : meet) {
                CHECK(distance_to_box(e1, b) >= box_gap);
                CHECK(distance_to_box(e2, b) >= box_gap);
            }
            // Other lines stay a haloed tube's half width clear of its ends.
            for (int i = 0; i < plan.route_count; i++) {
                if (on_route(plan.routes[i], band.at))
                    continue;
                for (const pg::PathPoint& q : pts[i]) {
                    CHECK(std::hypot(q.x - e1.x, q.y - e1.y) >= tube_half);
                    CHECK(std::hypot(q.x - e2.x, q.y - e2.y) >= tube_half);
                }
            }
        }
    }
    REQUIRE(checked > 0);
}

TEST_CASE("Overview plan: every visible bend on the mock rigs is rounded",
          "[system_path][route_spacing]") {
    for (const Rig& rig : mock_rigs()) {
        CAPTURE(rig.name);
        const SystemPathData& d = *rig.data;
        const SysLayout L = compute_sys_layout(d, rig.area);
        PathPlan plan;
        OverviewBoxes boxes;
        plan_overview(d, L, plan, boxes);
        const std::vector<Box> meet = meeting_places(d, L, boxes, plan);
        for (int i = 0; i < plan.route_count; i++) {
            const Route& r = plan.routes[i];
            for (int k = 0; k + 1 < r.path.count; k++) {
                const pg::PathSeg& a = r.path.segs[k];
                const pg::PathSeg& b = r.path.segs[k + 1];
                if (b.type == pg::PathSeg::ARC && r.style[k + 1].painted) {
                    CAPTURE(i, k);
                    CHECK(b.radius >= 2.0f); // a bend drawn as an arc you can see
                }
                if (a.type != pg::PathSeg::LINE || b.type != pg::PathSeg::LINE)
                    continue;
                if (!r.style[k].painted || !r.style[k + 1].painted)
                    continue; // a turn under a box
                bool boxed = false;
                for (const Box& m : meet)
                    boxed = boxed || m.contains(a.p1, 0.0f);
                if (boxed)
                    continue;
                const float ax = a.p1.x - a.p0.x, ay = a.p1.y - a.p0.y;
                const float bx = b.p1.x - b.p0.x, by = b.p1.y - b.p0.y;
                const float la = std::hypot(ax, ay), lb = std::hypot(bx, by);
                if (la < 1e-3f || lb < 1e-3f)
                    continue;
                CAPTURE(i, k, a.p1.x, a.p1.y);
                // Two straight pieces meeting at an angle are a hard corner.
                CHECK(std::fabs(ax * by - ay * bx) / (la * lb) < 0.02f);
            }
        }
    }
}

TEST_CASE("Overview plan: each tube on the full-size rigs leans down in at most one jog",
          "[system_path][route_spacing]") {
    // A tube drops from its unit, jogs once on a diagonal and drops into its end: never a
    // level run with square bends, never a second jog. Box interiors and what follows them
    // are the junction's outlet, not the tube.
    for (const Rig& rig : mock_rigs()) {
        if (std::string(rig.name).find("micro") != std::string::npos)
            continue;
        CAPTURE(rig.name);
        const SystemPathData& d = *rig.data;
        const SysLayout L = compute_sys_layout(d, rig.area);
        if (!L.multi_tool)
            continue;
        PathPlan plan;
        OverviewBoxes boxes;
        plan_overview(d, L, plan, boxes);
        int leaning = 0;
        for (int i = 0; i < plan.route_count; i++) {
            const Route& r = plan.routes[i];
            int jogs = 0;
            bool in_jog = false;
            for (int k = 0; k < r.path.count && r.style[k].painted; k++) {
                const pg::PathSeg& s = r.path.segs[k];
                if (s.type != pg::PathSeg::LINE)
                    continue;
                const float dx = std::fabs(s.p1.x - s.p0.x), dy = std::fabs(s.p1.y - s.p0.y);
                if (dx < 1.0f) {
                    in_jog = false;
                    continue;
                }
                CHECK_FALSE((dy < 1.0f && dx >= 2 * (float)d.tube_gauge));
                leaning += dy >= 1.0f;
                jogs += !in_jog;
                in_jog = true;
            }
            CAPTURE(i);
            CHECK(jogs <= 1);
        }
        CHECK(leaning > 0);
    }
}

TEST_CASE("Overview plan: one toolhead's lines drop from each unit onto one bus into the hub",
          "[system_path][filament_path][bus]") {
    auto d = multi();
    const SysLayout L = compute_sys_layout(*d, AREA);
    const PathPlan& plan = plan_of(*d);
    const float hub_top = (float)(L.hub_y - L.hub_h / 2);
    float bus_y[2] = {};
    for (int u = 0; u < 2; u++) {
        CAPTURE(u);
        const Route& r = plan.routes[u];
        const pg::PathPoint a = seg_start(r.path.segs[0]);
        REQUIRE(a.y < hub_top);
        // Straight down from under the unit first.
        const pg::PathSeg& drop = r.path.segs[0];
        REQUIRE(drop.type == pg::PathSeg::LINE);
        CHECK(drop.p1.x == Catch::Approx(a.x));
        CHECK(drop.p1.y > a.y);
        // Then level along the bus, then straight down into the hub's top at its center.
        const pg::PathSeg* run = nullptr;
        const pg::PathSeg* in = nullptr;
        for (int k = 0; k < r.path.count; k++) {
            const pg::PathSeg& s = r.path.segs[k];
            if (s.type != pg::PathSeg::LINE)
                continue;
            if (std::fabs(s.p1.y - s.p0.y) < 0.01f && std::fabs(s.p1.x - s.p0.x) > 1.0f)
                run = &s;
            if (std::fabs(s.p1.y - hub_top) < 0.5f)
                in = &s;
        }
        REQUIRE(run != nullptr);
        REQUIRE(in != nullptr);
        bus_y[u] = run->p0.y;
        CHECK(in->p0.x == Catch::Approx((float)L.center_x));
        CHECK(in->p1.x == Catch::Approx((float)L.center_x));
    }
    CHECK(bus_y[0] == Catch::Approx(bus_y[1]));
}

TEST_CASE("Overview plan: a short overview lowers its combiner under the units' bus",
          "[system_path][filament_path][bus]") {
    auto d = multi();
    // Short enough that the combiner's place (0.44 of the run down) stands over the bus.
    const int32_t h = GENERATE(110, 130, 150, 170);
    CAPTURE(h);
    const lv_area_t area = {0, 0, 399, h - 1};
    const SysLayout L = compute_sys_layout(*d, area);
    // The bus runs a drop (19.5 px) under the row the lines merge at, the combiner a leg (13 px)
    // under the bus: 9 px fillets, 4 px of slack. Where the head stands too close for that,
    // the combiner stands as low as it can, a fillet over the head.
    const int32_t head_top =
        L.tools_y + helix::ui::toolhead_bounds(d->toolhead_style, 0, 0, L.head_scale).top;
    CAPTURE(L.merge_y, L.hub_y, L.hub_h, head_top);
    CHECK((L.hub_y - L.hub_h / 2 >= L.merge_y + 32 || L.hub_y + L.hub_h / 2 >= head_top - 10));
    PathPlan plan;
    OverviewBoxes boxes;
    plan_overview(*d, L, plan, boxes);
    // No unit's line climbs on its way into the combiner.
    for (int u = 0; u < 2; u++) {
        CAPTURE(u);
        const pg::FilamentPath& p = plan.routes[u].path;
        const float len = pg::path_length(p);
        float last = -1e9f;
        bool climbs = false;
        for (int k = 0; k <= 400; ++k) {
            const float y = pg::path_point_at(p, len * (float)k / 400.0f).y;
            climbs = climbs || y < last - 0.05f;
            last = std::max(last, y);
        }
        CHECK_FALSE(climbs);
    }
}

TEST_CASE("Overview plan: the active unit's line fills only once the toolhead sensor reads",
          "[system_path][filament_path][sensor_bound]") {
    auto d = multi();
    d->has_toolhead_sensor = true;
    SECTION("the hub reads it, the toolhead does not: nothing filled") {
        d->filament_segment = PathSegment::OUTPUT;
        CHECK(filled_prefix(plan_of(*d).routes[0]).count == 0);
    }
    SECTION("the toolhead reads it: filled down to the toolhead band, not into the nozzle") {
        d->filament_segment = PathSegment::TOOLHEAD;
        const PathPlan& plan = plan_of(*d);
        const Route& r = plan.routes[0];
        const pg::FilamentPath filled = filled_prefix(r);
        REQUIRE(filled.count > 0);
        REQUIRE(filled.count < r.path.count);
        REQUIRE(plan.band_count > 0);
        const float toolhead_y = plan.bands[plan.band_count - 1].at.y;
        CHECK(seg_end(filled.segs[filled.count - 1]).y == Catch::Approx(toolhead_y).margin(0.5));
    }
}

TEST_CASE("Overview plan: a parked tool loaded to its nozzle shows its filament",
          "[system_path][filament_path][sensor_bound]") {
    auto d = two_toolheads(false);
    d->active_unit = 0;
    d->active_tool = 0;
    d->filament_loaded = true;
    d->filament_segment = PathSegment::NOZZLE;
    SECTION("its tool reads nothing: an empty line") {
        auto p = plan_boxes(*d);
        const Route* r = route_from(*p, (float)d->unit_x_positions[2]);
        REQUIRE(r != nullptr);
        CHECK(filled_prefix(*r).count == 0);
    }
    SECTION("its lane is loaded at that tool: filled in that lane's color") {
        d->tool_lane_segment[1] = PathSegment::NOZZLE;
        d->tool_lane_color[1] = kOwl;
        auto p = plan_boxes(*d);
        const Route* r = route_from(*p, (float)d->unit_x_positions[2]);
        REQUIRE(r != nullptr);
        CHECK(filled_prefix(*r).count == r->path.count);
        CHECK(lv_color_eq(r->style[0].bore, lv_color_hex(kOwl)));
        CHECK(r->style[0].wall == TubeWall::Plain);
    }
}

TEST_CASE("Overview plan: a strand faulted at the toolhead fills the run into the head",
          "[system_path][filament_path][toolhead_strand]") {
    auto d = multi();
    d->active_unit = -1;
    d->filament_loaded = false;
    d->filament_segment = PathSegment::NONE;
    d->unit_hub_triggered[0] = false;
    d->has_toolhead_sensor = true;
    d->toolhead_sensor_triggered = true;
    d->error_segment = PathSegment::TOOLHEAD;
    for (const bool bypass : {false, true}) {
        CAPTURE(bypass);
        d->has_bypass = bypass;
        const PathPlan& plan = plan_of(*d);
        REQUIRE(plan.trunk_route >= 0);
        const Route& t = plan.routes[plan.trunk_route];
        const SpanStyle& run = t.style[t.path.count - 1];
        CHECK(run.filled);
        CHECK(run.wall == TubeWall::Plain);
        CHECK(lv_color_eq(run.bore, d->color_error));
        bool above = false; // nothing above the run filled or error-walled
        for (int i = 0; i + 1 < t.path.count; i++)
            above |= t.style[i].filled || t.style[i].wall == TubeWall::Error;
        CHECK_FALSE(above);
        bool head_band = false;
        for (int i = 0; i < plan.band_count; i++)
            head_band |= plan.bands[i].state == BandState::Error;
        CHECK_FALSE(head_band);
    }
}
