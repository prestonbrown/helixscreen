// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// decide_bed_mesh_tile_layout()'s flags for each rung and state. Rung choice itself is
// choose_size_rung's (test_size_rung.cpp). The needs below are the boxes BedMeshTileWidget
// measured at the medium tier.

#include "src/ui/panel_widgets/bed_mesh_tile_layout.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// A mesh is loaded: every rung draws.
constexpr RungNeeds kLoaded{rung_box(26, 40),  rung_box(76, 39),  rung_box(40, 60),
                            rung_box(53, 69),  rung_box(163, 97), rung_box(163, 159),
                            rung_box(253, 244)};
/// No mesh, nothing printing: Strip and Column would draw what Glance does, and Full holds
/// two stacked buttons.
constexpr RungNeeds kEmptyIdle{
    rung_box(18, 19),  {}, {}, rung_box(56, 101), rung_box(179, 54), rung_box(163, 187),
    rung_box(253, 244)};
/// No mesh while printing: the buttons are gone, so Full needs no more than Cell's content.
constexpr RungNeeds kEmptyPrinting{
    rung_box(18, 19),  {}, {}, rung_box(56, 101), rung_box(179, 54), rung_box(163, 159),
    rung_box(253, 244)};

struct Scenario {
    bool loaded = true;
    bool printing = false;
    bool full_tier = true;
    bool canvas = true;
    int profiles = 2;
    bool panel = true;
};

BedMeshTileVerdict verdict_for(int w, int h, const Scenario& s = {}) {
    BedMeshTileInput in;
    in.content_w = w;
    in.content_h = h;
    in.mesh_loaded = s.loaded;
    in.print_active = s.printing;
    in.full_tier = s.full_tier;
    in.canvas_available = s.canvas;
    in.panel_available = s.panel;
    in.profile_count = s.profiles;
    in.needs = s.loaded ? kLoaded : (s.printing ? kEmptyPrinting : kEmptyIdle);
    return decide_bed_mesh_tile_layout(in);
}

} // namespace

TEST_CASE("bed_mesh_tile layout: flags follow the rung", "[bed_mesh_tile][layout]") {
    struct Row {
        const char* name;
        int w, h;
        Scenario scenario;
        SizeRung rung;
        int decimals; // 0: not the point of the row
        bool map, glyph, range, details, scale, footer, render_3d, empty_text;
    };
    const Scenario no_mesh{false};
    const Scenario no_canvas{true, false, true, false};
    const Row rows[] = {
        // name          w    h   scenario  rung  dec  map glyph range details scale footer 3d empty
        {"smallest",
         26,
         40,
         {},
         SizeRung::Glance,
         2,
         false,
         true,
         true,
         false,
         false,
         false,
         false,
         false},
        {"middle",
         163,
         97,
         {},
         SizeRung::Wide,
         3,
         true,
         false,
         false,
         true,
         false,
         false,
         false,
         false},
        {"largest",
         600,
         600,
         {},
         SizeRung::Large,
         3,
         true,
         false,
         false,
         false,
         true,
         true,
         true,
         false},
        {"no mesh", 163, 187, no_mesh, SizeRung::Full, 0, false, true, false, false, false, false,
         false, true},
        {"no mesh, smallest", 18, 19, no_mesh, SizeRung::Glance, 0, false, true, false, false,
         false, false, false, false},
        {"no renderer", 253, 244, no_canvas, SizeRung::Large, 0, false, true, false, false, false,
         true, false, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto v = verdict_for(r.w, r.h, r.scenario);
        CHECK(v.rung == r.rung);
        if (r.decimals) {
            CHECK(v.decimals == r.decimals);
        }
        CHECK(v.show_map == r.map);
        CHECK(v.show_glyph == r.glyph);
        CHECK(v.show_range == r.range);
        CHECK(v.show_details == r.details);
        CHECK(v.show_scale == r.scale);
        CHECK(v.show_footer == r.footer);
        CHECK(v.render_3d == r.render_3d);
        CHECK(v.show_empty_text == r.empty_text);
    }
}

TEST_CASE("bed_mesh_tile layout: when a button or the 3D view is offered",
          "[bed_mesh_tile][layout]") {
    struct Row {
        const char* name;
        int w, h;
        Scenario scenario; // loaded, printing, full_tier, canvas, profiles, panel
        bool calibrate, load_profile, render_3d;
    };
    const Row rows[] = {
        {"Large on a full-tier board", 253, 244, {true, false, true}, false, false, true},
        {"limited board", 253, 244, {true, false, false}, false, false, false},
        {"one short of Large", 252, 244, {true, false, true}, false, false, false},
        {"Large, no mesh", 253, 244, {false, false, true, true, 0}, true, false, false},
        {"idle, no mesh", 163, 187, {false}, true, true, false},
        {"nothing stored", 163, 187, {false, false, true, true, 0}, true, false, false},
        {"below Full", 179, 158, {false}, false, false, false},
        {"printing", 163, 187, {false, true}, false, false, false},
        {"mesh loaded", 163, 187, {true}, false, false, false},
        {"no Bed Mesh panel", 163, 187, {false, false, true, true, 2, false}, true, false, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        const auto v = verdict_for(r.w, r.h, r.scenario);
        CHECK(v.show_calibrate == r.calibrate);
        CHECK(v.show_load_profile == r.load_profile);
        CHECK(v.render_3d == r.render_3d);
    }
    // The 2D heatmap still fills the Large rung on a limited board.
    CHECK(verdict_for(253, 244, {true, false, false}).show_map);
}
