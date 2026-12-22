// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The multi-unit overview's route plan. Single-tool cases run on a 400x400
// frame with unit stems at x = 100 and 300 and the default head at extruder
// scale 10: entry 20, merge 32, hub 159 (h 41), nozzle 336 (art top 299, bottom
// 372, inlet 304).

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
    CHECK(near(seg_end(active.path.segs[active.path.count - 1]), 200, 304, 0.5f));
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
    CHECK(near(seg_end(trunk.path.segs[trunk.path.count - 1]), 200, 304, 0.5f));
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
    CHECK(near(seg_end(bypass.path.segs[bypass.path.count - 1]), (float)L.center_x, 304, 0.5f));
    CHECK(bypass.style[bypass.path.count - 1].filled);
    CHECK(lv_color_eq(bypass.style[bypass.path.count - 1].bore, lv_color_hex(kOwl)));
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
        CHECK(near(seg_end(r.path.segs[r.path.count - 1]), 200, 304, 0.5f));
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
    // Twelve units split 10 + 2: the second group's are the last cards of the row.
    const int count = 12;
    auto d = scrolled_off_fleet(count, 10);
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

    // A repeated draw reuses the routing, and draws what a fresh route draws.
    plan_overview(*d, compute_sys_layout(*d, area), *plan, boxes);
    CHECK(d->route_memo.searches == 1);
    auto cold = std::make_unique<SystemPathData>(*d);
    cold->route_memo = {};
    auto cold_plan = std::make_unique<PathPlan>();
    plan_overview(*cold, compute_sys_layout(*cold, area), *cold_plan, boxes);
    CHECK(same_routes(*plan, *cold_plan));

    // A unit's stem moving routes again, and so does a taller canvas.
    d->unit_x_positions[1] += 12;
    plan_overview(*d, compute_sys_layout(*d, area), *plan, boxes);
    CHECK(d->route_memo.searches == 2);
    const lv_area_t taller = {0, 0, 399, 259};
    plan_overview(*d, compute_sys_layout(*d, taller), *plan, boxes);
    CHECK(d->route_memo.searches == 3);

    // The lean shortfall searches once per canvas size, and answers as a fresh one.
    d->route_memo = {};
    overview_lean_shortfall(*d, area);
    const int32_t kept = overview_lean_shortfall(*d, area);
    CHECK(d->route_memo.searches == 1);
    cold = std::make_unique<SystemPathData>(*d);
    cold->route_memo = {};
    CHECK(overview_lean_shortfall(*cold, area) == kept);
    overview_lean_shortfall(*d, taller);
    CHECK(d->route_memo.searches == 2);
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

TEST_CASE("Overview plan: a unit's line fills only as far as a sensor past its hub reads",
          "[system_path][filament_path][sensor_bound]") {
    auto d = multi();
    d->unit_hub_triggered[1] = true;
    d->unit_lane_segment[1] = PathSegment::OUTPUT;
    d->unit_lane_color[1] = kOwl;
    d->has_toolhead_sensor = true;
    d->filament_segment = PathSegment::OUTPUT;
    {
        // Each hub reads its filament and no sensor beyond does.
        const PathPlan& plan = plan_of(*d);
        CHECK(filled_prefix(plan.routes[0]).count == 0);
        CHECK(filled_prefix(plan.routes[1]).count == 0);
        CHECK(plan.routes[1].style[0].wall == TubeWall::Plain);
    }

    // The toolhead reads it: filled down to the toolhead band, not into the nozzle.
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
