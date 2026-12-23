// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_path_canvas.h"
#include "ui_toolhead_badge.h"
#include "ui_toolhead_view.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "baked_art.h"
#include "config.h"
#include "display_numbering.h"
#include "lvgl/lvgl.h"
#include "settings_manager.h"
#include "src/ui/filament/ui_filament_path_internal.h"
#include "src/ui/filament/ui_filament_path_plan.h"
#include "src/ui/filament/ui_system_path_plan.h"
#include "test_helpers/sample_checks.h"
#include "toolhead_art.h"
#include "toolhead_style.h"
#include "unit_colors.h"

#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::ui::fpath;
using helix::ToolheadStyle;
using helix::ui::fit_toolhead;
using helix::ui::GlyphBounds;
using namespace helix;
using namespace helix::ui;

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

struct Canvas {
    lv_draw_buf_t* buf;
    lv_obj_t* obj;
    explicit Canvas(lv_obj_t* parent) {
        buf = lv_draw_buf_create(300, 300, LV_COLOR_FORMAT_ARGB8888, 0);
        obj = lv_canvas_create(parent);
        lv_canvas_set_draw_buf(obj, buf);
    }
    ~Canvas() {
        lv_obj_delete(obj);
        lv_draw_buf_destroy(buf);
    }
    bool draw(ToolheadStyle style, std::optional<lv_color_t> filament, int32_t scale,
              const UnitColors& colors = {}) {
        lv_canvas_fill_bg(obj, lv_color_black(), LV_OPA_TRANSP);
        lv_layer_t layer;
        lv_canvas_init_layer(obj, &layer);
        const bool drawn =
            draw_toolhead_art(&layer, style, 150, 150, filament, scale, LV_OPA_COVER, colors);
        lv_canvas_finish_layer(obj, &layer);
        return drawn;
    }
    const uint8_t* at(int32_t x, int32_t y) const {
        return buf->data + y * buf->header.stride + x * 4;
    }
};

/// One printer in the config, put back as it was on the way out.
class OnePrinterConfig {
  public:
    OnePrinterConfig() : cfg_(Config::get_instance()) {
        saved_data_ = ConfigTestAccess::data(*cfg_);
        saved_active_ = ConfigTestAccess::active_printer_id(*cfg_);
        setup_printer_data(*cfg_, json::object());
    }
    ~OnePrinterConfig() {
        ConfigTestAccess::data(*cfg_) = saved_data_;
        ConfigTestAccess::active_printer_id(*cfg_) = saved_active_;
    }

  private:
    Config* cfg_;
    json saved_data_;
    std::string saved_active_;
};

// Aftermarket heads no stock printer ships with: drawn for the manual pick only.
const std::set<std::string> kAftermarketHeads = {"a4t", "jabberwocky", "bambu", "xol"};

} // namespace

// Every toolhead style's drawn bounds lie inside the canvas that draws it, at the head
// scale and canvas shape of every breakpoint: a short canvas shrinks the head (#1873),
// and a per-lane head by a side edge moves in from it (#2214), instead of drawing it past
// the edge. The overview's tool row badges each head under its own glyph.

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

TEST_CASE("fit_toolhead honours a scale ceiling and a box too small", "[toolhead_view]") {
    const lv_area_t big{0, 0, 999, 999};
    CHECK(fit_toolhead(ToolheadStyle::DEFAULT, big, 12).scale == 12);
    const lv_area_t tiny{0, 0, 2, 2};
    CHECK(fit_toolhead(ToolheadStyle::DEFAULT, tiny).scale == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "toolhead art: a printed head fills its regions with the picked colors",
                 "[toolhead-art]") {
    OnePrinterConfig config;
    const ToolheadStyle style = ToolheadStyle::STEALTHBURNER;
    const ToolheadArt* art = toolhead_art_for(style);
    REQUIRE(art != nullptr);
    REQUIRE(unit_color_region_drawn(art->color_regions, UnitColorRegion::Accent));
    const UnitColors picked{std::nullopt, 0x2040ff, std::nullopt};
    SettingsManager::instance().set_toolhead_colors("extruder", picked);
    CHECK(toolhead_colors_for(style) == picked);

    Canvas c(test_screen());
    const auto count = [&c](auto&& match) {
        int n = 0;
        for (int32_t y = 0; y < 300; ++y)
            for (int32_t x = 0; x < 300; ++x)
                n += c.at(x, y)[3] > 200 && match(c.at(x, y)) ? 1 : 0;
        return n;
    };
    const auto blue = [](const uint8_t* p) { return p[0] > 140 && p[1] < 90 && p[2] < 60; };
    const auto red = [](const uint8_t* p) { return p[2] > 140 && p[1] < 80 && p[0] < 80; };
    // Both tiers: the path tier at the smaller scale, the full one at the larger.
    for (int32_t scale : {7, 16}) {
        INFO("scale " << scale);
        REQUIRE(c.draw(style, std::nullopt, scale));
        CHECK(count(blue) == 0);
        const int shell = count(red);
        CHECK(shell > 100);
        REQUIRE(c.draw(style, std::nullopt, scale, picked));
        CHECK(count(blue) > shell * 3 / 4);
        CHECK(count(red) < shell / 20);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "toolhead art: the tip takes the filament color",
                 "[toolhead-art]") {
    Canvas c(test_screen());
    REQUIRE(c.draw(ToolheadStyle::CREALITY_K2, lv_color_hex(0x00ff00), 16));
    int green = 0;
    for (int32_t y = 0; y < 300; ++y) {
        for (int32_t x = 0; x < 300; ++x) {
            const uint8_t* p = c.at(x, y);
            green += (p[3] > 8 && p[1] > 110 && p[0] < 60 && p[2] < 60) ? 1 : 0;
        }
    }
    CHECK(green > 4);
}

TEST_CASE("toolhead art: every database style names drawn art, every stock head is named",
          "[toolhead-art]") {
    std::ifstream in("assets/config/printer_database.json");
    REQUIRE(in.good());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const nlohmann::json db = nlohmann::json::parse(text, nullptr, false);
    REQUIRE(db.is_object());
    REQUIRE(db.contains("printers"));

    std::set<std::string> named;
    for (const auto& printer : db["printers"]) {
        const auto it = printer.find("toolhead_style");
        if (it == printer.end() || !it->is_string() || it->get<std::string>().empty()) {
            continue;
        }
        const std::string name = it->get<std::string>();
        INFO(printer["id"].get<std::string>() << " toolhead_style=\"" << name << "\"");
        const ToolheadStyle style = toolhead_style_from_name(name);
        REQUIRE(style != ToolheadStyle::AUTO);
        CHECK((style == ToolheadStyle::DEFAULT || toolhead_art_for(style) != nullptr));
        named.insert(name);
    }

    for (int i = 0; i < kToolheadArtCount; ++i) {
        const ToolheadArt& art = kToolheadArt[i];
        INFO("art " << art.id);
        CHECK(toolhead_art_for(art.style) == &art);
        CHECK(toolhead_style_from_name(art.id) == art.style);
        CHECK(named.count(art.id) + kAftermarketHeads.count(art.id) == 1);
    }
}
