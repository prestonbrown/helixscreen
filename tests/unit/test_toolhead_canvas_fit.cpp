// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_toolhead_canvas_fit.cpp
 * @brief Every toolhead style's drawn bounds lie inside the canvas that draws it, at the head
 *        scale and canvas shape of every breakpoint: a short canvas shrinks the head (#1873),
 *        and a per-lane head by a side edge moves in from it (#2214), instead of drawing it past
 *        the edge. The overview's tool row badges each head under its own glyph.
 */

#include "ui_filament_path_canvas.h"
#include "ui_toolhead_badge.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "display_numbering.h"
#include "lvgl/lvgl.h"
#include "settings_manager.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"
#include "src/ui/filament/ui_system_path_plan.h"
#include "test_helpers/sample_checks.h"

#include <algorithm>
#include <iterator>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::fpath;
using helix::ToolheadStyle;
using helix::ui::GlyphBounds;

namespace {

/// One canvas width and the head scale (LV_MAX(8, space_md)) of a breakpoint, micro (480x272)
/// through xxlarge.
struct Breakpoint {
    int32_t scale;
    int32_t width;
};
constexpr Breakpoint kBreakpoints[] = {{8, 260},  {8, 340},  {10, 420},
                                       {12, 520}, {16, 680}, {20, 880}};
/// Canvas heights from a 480x272 screen's short path to a 1280x720 one's.
constexpr int32_t kHeights[] = {60, 140, 560};
constexpr int kLastStyle = helix::kLastToolheadStyle;

/// The default head and the widest and tallest of all, which the edges are tightest for.
std::vector<ToolheadStyle> edge_styles() {
    ToolheadStyle widest = ToolheadStyle::DEFAULT, tallest = ToolheadStyle::DEFAULT;
    int32_t w = 0, h = 0;
    for (int s = static_cast<int>(ToolheadStyle::DEFAULT); s <= kLastStyle; ++s) {
        const auto style = static_cast<ToolheadStyle>(s);
        const GlyphBounds g = helix::ui::toolhead_bounds(style, 0, 0, 16);
        if (g.right - g.left > w) {
            w = g.right - g.left;
            widest = style;
        }
        if (g.bottom - g.top > h) {
            h = g.bottom - g.top;
            tallest = style;
        }
    }
    return {ToolheadStyle::DEFAULT, widest, tallest};
}

struct ScopedStyle {
    ToolheadStyle previous;
    explicit ScopedStyle(ToolheadStyle style) {
        helix::SettingsManager::instance().init_subjects();
        previous = helix::SettingsManager::instance().get_toolhead_style();
        helix::SettingsManager::instance().set_toolhead_style(style);
    }
    ~ScopedStyle() {
        helix::SettingsManager::instance().set_toolhead_style(previous);
    }
};

/// The rows' bounds against the canvas, spelled out so a failure names the edge.
std::string describe(const GlyphBounds& g, const lv_area_t& a) {
    return "glyph [" + std::to_string(g.left) + "," + std::to_string(g.top) + "]-[" +
           std::to_string(g.right) + "," + std::to_string(g.bottom) + "] canvas [" +
           std::to_string(a.x1) + "," + std::to_string(a.y1) + "]-[" + std::to_string(a.x2) + "," +
           std::to_string(a.y2) + "]";
}

bool lies_inside(const GlyphBounds& g, const lv_area_t& a) {
    return g.left >= a.x1 && g.right <= a.x2 && g.top >= a.y1 && g.bottom <= a.y2;
}

/// A per-lane head drawn on column @p x, and its tool tag, stay inside the canvas's side edges.
/// Empty when they do, else what crosses which edge.
std::string side_overhang(int32_t x, int32_t y, int32_t scale, int tool, const lv_area_t& a) {
    const GlyphBounds b = toolhead_glyph_bounds(x + path_toolhead_inlet(y, scale).dx, y, scale);
    const helix::ui::ToolBadgeLook look = helix::ui::tool_badge_look();
    const lv_area_t tag = helix::ui::toolhead_badge_rect(
        b, helix::ui::tool_badge_width(look, helix::ui::tool_label(tool).c_str()), look.height,
        look.inset);
    if (lies_inside(b, a) && tag.x1 >= a.x1 && tag.x2 <= a.x2)
        return {};
    return describe(b, a) + " tag x [" + std::to_string(tag.x1) + "," + std::to_string(tag.x2) +
           "]";
}

/// Lanes spread evenly across the canvas, the outer ones half a lane in from its edges.
lv_obj_t* make_canvas(lv_obj_t* parent, int topology, int32_t w, int32_t h, int slots = 4) {
    lv_obj_t* obj = ui_filament_path_canvas_create(parent);
    lv_obj_set_pos(obj, 10, 20);
    lv_obj_set_size(obj, w, h);
    ui_filament_path_canvas_set_topology(obj, topology);
    ui_filament_path_canvas_set_slot_count(obj, slots);
    ui_filament_path_canvas_set_slot_width(obj, slots == 4 ? w / 5 : w / slots);
    ui_filament_path_canvas_set_slot_overlap(obj, 0);
    lv_obj_update_layout(parent);
    return obj;
}

} // namespace

TEST_CASE("Overview layout keeps every head inside its canvas", "[toolhead_fit][system_path]") {
    helix::test::SampleChecks samples;
    helix::ui::syspath::SystemPathData d;
    int checked = 0;
    for (const ToolheadStyle style : edge_styles()) {
        d.toolhead_style = style;
        for (const Breakpoint& bp : kBreakpoints) {
            d.extruder_scale = bp.scale;
            for (int32_t h : kHeights) {
                const lv_area_t area = {10, 20, 10 + bp.width - 1, 20 + h - 1};
                for (int tools : {1, 4}) {
                    d.total_tools = tools;
                    const auto L = helix::ui::syspath::compute_sys_layout(d, area);
                    const int32_t scale = tools > 1 ? L.tool_scale : L.head_scale;
                    const int32_t cx = tools > 1 ? L.x_off + L.width / 2 : L.center_x;
                    const GlyphBounds g = helix::ui::toolhead_bounds(
                        style, cx + helix::ui::toolhead_inlet(style, L.tools_y, scale).dx,
                        L.tools_y, scale);
                    SAMPLE_CHECK(samples, lies_inside(g, area),
                                 "style " + std::to_string(static_cast<int>(style)) +
                                     " head scale " + std::to_string(bp.scale) + " tools " +
                                     std::to_string(tools) + " " + describe(g, area));
                    ++checked;
                }
            }
        }
    }
    samples.done(checked);
}

TEST_CASE_METHOD(LVGLTestFixture, "Hub path canvas keeps every head inside its canvas",
                 "[toolhead_fit][filament-path]") {
    helix::test::SampleChecks samples;
    int checked = 0;
    for (const ToolheadStyle toolhead : edge_styles()) {
        ScopedStyle style(toolhead);
        for (int topology : {0, 1}) {
            for (const Breakpoint& bp : kBreakpoints) {
                for (int32_t h : kHeights) {
                    lv_obj_t* obj = make_canvas(test_screen(), topology, bp.width, h);
                    FilamentPathData* data = get_data(obj);
                    data->theme.extruder_scale = bp.scale;
                    const BaseGeometry g = compute_base_geometry(obj, data);
                    const lv_area_t area = {g.x_off, g.y_off, g.x_off + g.width - 1,
                                            g.y_off + g.height - 1};
                    const LinearHubFrame f = compute_linear_hub_frame(*data, g);
                    const GlyphBounds b = toolhead_glyph_bounds(f.head_x, f.nozzle_y, f.tool_scale);
                    SAMPLE_CHECK(samples, lies_inside(b, area),
                                 "style " + std::to_string(static_cast<int>(toolhead)) +
                                     " topology " + std::to_string(topology) + " head scale " +
                                     std::to_string(bp.scale) + " " + describe(b, area));
                    ++checked;
                    lv_obj_delete(obj);
                }
            }
        }
    }
    samples.done(checked);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Per-lane and mixed path canvases keep every head inside their canvas",
                 "[toolhead_fit][filament-path]") {
    // A hub lane shares one head with the other hub-routed lanes; an edge lane is the hard one.
    struct Lanes {
        int topology;
        int slots;
        int hub_lane; // -1: none
    };
    constexpr Lanes kLanes[] = {{2, 4, -1}, {2, 8, -1}, {3, 4, -1}, {3, 8, -1},
                                {3, 4, 0},  {3, 4, 3},  {3, 8, 0},  {3, 8, 7}};
    helix::test::SampleChecks samples;
    int checked = 0;
    for (const ToolheadStyle toolhead : edge_styles()) {
        ScopedStyle style(toolhead);
        for (const Lanes& l : kLanes) {
            for (const Breakpoint& bp : kBreakpoints) {
                for (int32_t h : kHeights) {
                    lv_obj_t* obj = make_canvas(test_screen(), l.topology, bp.width, h, l.slots);
                    if (l.hub_lane >= 0) {
                        ui_filament_path_canvas_set_slot_hub_routed(obj, l.hub_lane, true);
                    }
                    FilamentPathData* data = get_data(obj);
                    data->theme.extruder_scale = bp.scale;
                    const BaseGeometry g = compute_base_geometry(obj, data);
                    const lv_area_t area = {g.x_off, g.y_off, g.x_off + g.width - 1,
                                            g.y_off + g.height - 1};
                    const ParallelRows rows = parallel_rows(*data, g);
                    const MixedFrame f = compute_mixed_frame(*data, g);
                    const std::string where =
                        "style " + std::to_string(static_cast<int>(toolhead)) + " topology " +
                        std::to_string(l.topology) + " slots " + std::to_string(l.slots) +
                        " hub lane " + std::to_string(l.hub_lane) + " head scale " +
                        std::to_string(bp.scale) + " ";
                    if (l.hub_lane >= 0) {
                        SAMPLE_CHECK(samples, f.hub_count == 1, where + "no shared head");
                        ++checked;
                    }
                    const int32_t y = l.topology == 2 ? rows.toolhead_y : f.toolhead_y;
                    const int32_t scale = l.topology == 2 ? rows.tool_scale : f.tool_scale;
                    for (int i = 0; i < l.slots; ++i) {
                        const int32_t x = l.topology == 2   ? parallel_head_x(*data, g, rows, i)
                                          : i == l.hub_lane ? f.shared_head_x
                                                            : f.head_x[i];
                        const std::string out = side_overhang(x, y, scale, i, area);
                        SAMPLE_CHECK(samples, out.empty(),
                                     where + "head " + std::to_string(i) + " " + out);
                        ++checked;
                    }
                    lv_obj_delete(obj);
                }
            }
        }
    }
    samples.done(checked);
}

TEST_CASE("Overview tool row puts each badge under its own head", "[toolhead_badge][system_path]") {
    // The overview's path area on a 480x272 and an 800x480 screen, with the head scale
    // (LV_MAX(8, space_md)) and tool badge (height, minimum width) each draws at.
    struct Screen {
        int32_t w, h, scale, badge_h, badge_w;
    };
    constexpr Screen kScreens[] = {{285, 150, 8, 14, 18}, {430, 279, 10, 16, 22}};
    constexpr int kToolCounts[] = {2, 4, 7};
    constexpr int32_t kInset = 2;
    helix::test::SampleChecks samples;
    helix::ui::syspath::SystemPathData d;
    for (int s = static_cast<int>(ToolheadStyle::DEFAULT); s <= kLastStyle; ++s) {
        d.toolhead_style = static_cast<ToolheadStyle>(s);
        for (const Screen& screen : kScreens) {
            d.extruder_scale = screen.scale;
            const lv_area_t area = {0, 0, screen.w - 1, screen.h - 1};
            for (int tools : kToolCounts) {
                d.total_tools = tools;
                const auto L = helix::ui::syspath::compute_sys_layout(d, area);
                for (int t = 0; t < tools; ++t) {
                    const int32_t x =
                        helix::ui::syspath::calc_tool_x(t, tools, L.x_off, L.width) +
                        helix::ui::toolhead_inlet(d.toolhead_style, L.tools_y, L.tool_scale).dx;
                    const GlyphBounds g =
                        helix::ui::toolhead_bounds(d.toolhead_style, x, L.tools_y, L.tool_scale);
                    const lv_area_t badge = helix::ui::toolhead_badge_rect(
                        g, screen.badge_w, screen.badge_h, kInset, helix::ui::kToolRowBadgeCorner);
                    const int32_t badge_cx = (badge.x1 + badge.x2) / 2;
                    SAMPLE_CHECK(
                        samples, (badge_cx >= g.left && badge_cx <= g.right && badge.y2 <= area.y2),
                        "style " + std::to_string(s) + " screen " + std::to_string(screen.w) + "x" +
                            std::to_string(screen.h) + " tools " + std::to_string(tools) +
                            " tool " + std::to_string(t) + " badge x [" + std::to_string(badge.x1) +
                            "," + std::to_string(badge.x2) + "] bottom " +
                            std::to_string(badge.y2) + " " + describe(g, area));
                }
            }
        }
    }
    samples.done((kLastStyle - static_cast<int>(ToolheadStyle::DEFAULT) + 1) * std::size(kScreens) *
                 (2 + 4 + 7));
}
