// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where a baked unit drawing's spools stand, from the lane geometry the bake records.

#include "ams_unit_shell.h"
#include "unit_art_geometry.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui::tray;
using Catch::Approx;

TEST_CASE("unit art geometry: the unit view needs an outlet and a tap band per lane",
          "[unit-art][geometry]") {
    // The AMS Lite's two-high hubs share outlets between lanes, and the whole YAMMU cabinet
    // stacks one drawer's lanes over the other's.
    CHECK_FALSE(unit_view_fits(*unit_art_geometry("ams_lite", 4)));
    CHECK_FALSE(unit_view_fits(*unit_art_geometry("yammu", 8)));
    // Hand-moved lanes of a drawing that fits.
    UnitArtGeom moved = *unit_art_geometry("box_turtle", 2);
    ArtLaneGeom lanes[2] = {moved.lane[0], moved.lane[1]};
    moved.lane = lanes;
    REQUIRE(unit_view_fits(moved));
    // Each in its own band, level with its spool, but a hair apart: tubes and badges stack.
    const float mid = (lanes[0].box_x0 + lanes[0].box_x1 + lanes[1].box_x0 + lanes[1].box_x1) / 4;
    for (int i = 0; i < 2; ++i) {
        lanes[i].outlet_x = mid + (i ? 0.003f : -0.003f);
        lanes[i].outlet_y = (lanes[i].box_y0 + lanes[i].box_y1) / 2;
    }
    CHECK_FALSE(unit_view_fits(moved));
    // Numbered right to left, with outlets far apart: each spool stands in its neighbour's band.
    lanes[0] = *unit_art_geometry("box_turtle", 2)->lane;
    lanes[0].box_x0 += 0.5f;
    lanes[0].box_x1 += 0.5f;
    lanes[0].outlet_x += 0.5f;
    lanes[1] = *unit_art_geometry("box_turtle", 2)->lane;
    CHECK_FALSE(unit_view_fits(moved));
    // Every row of spools fits.
    for (const char* id : {"ace_pro",     "box_turtle",    "box_turtle_enclosed",
                           "ams_2_pro",   "ams",           "cfs",
                           "qidi_box",    "btt_vivid",     "kms",
                           "ams_ht",      "bmcu",          "night_owl",
                           "quattro_box", "mmx",           "3ms",
                           "ad5x_ifs",    "elegoo_canvas", "emu",
                           "yammu_upper", "yammu_lower"}) {
        for (int n = 1; n <= kMaxArtLanes; ++n) {
            if (const UnitArtGeom* geom = unit_art_geometry(id, n)) {
                CAPTURE(id, n);
                CHECK(unit_view_fits(*geom));
            }
        }
    }
}

TEST_CASE("unit art geometry: a unit with an entry sensor per lane draws it under each lane",
          "[unit-art][geometry][prep]") {
    // Each of these units carries a prep (entry) sensor per lane at a place a reference shows.
    for (const char* id : {"box_turtle", "quattro_box", "night_owl", "qidi_box", "emu"}) {
        int checked = 0;
        for (int n = 1; n <= kMaxArtLanes; ++n) {
            const UnitArtGeom* geom = unit_art_geometry(id, n);
            if (!geom)
                continue;
            ++checked;
            CAPTURE(id, n);
            for (int i = 0; i < n; ++i) {
                CAPTURE(i);
                CHECK(geom->lane[i].prep_n >= 3);
            }
        }
        CAPTURE(id);
        REQUIRE(checked > 0);
    }
    // No reference places a prep sensor on these units, so their drawings mark none.
    for (const char* id : {"3ms", "mmx", "bmcu"}) {
        int checked = 0;
        for (int n = 1; n <= kMaxArtLanes; ++n) {
            const UnitArtGeom* geom = unit_art_geometry(id, n);
            if (!geom)
                continue;
            ++checked;
            CAPTURE(id, n);
            for (int i = 0; i < n; ++i)
                CHECK(geom->lane[i].prep_n == 0);
        }
        CAPTURE(id);
        REQUIRE(checked > 0);
    }
    // The HTLFs have no prep sensor and no per-lane spool geometry to hang one on.
    for (const char* id : {"htlf", "claymore"}) {
        for (int n = 1; n <= kMaxArtLanes; ++n) {
            CAPTURE(id, n);
            CHECK(unit_art_geometry(id, n) == nullptr);
        }
    }
}

namespace {} // namespace

TEST_CASE("unit art geometry: a flange's distance is measured from its own center",
          "[unit-art][geometry]") {
    const ArtLaneGeom& g = unit_art_geometry("box_turtle", 4)->lane[1];
    CHECK(art_lane_flange_distance(g, g.near_x, g.near_y, true) == Approx(0.0f).margin(1e-5));
    CHECK(art_lane_flange_distance(g, g.far_x, g.far_y, false) == Approx(0.0f).margin(1e-5));
    // The other flange's center is a whole spool away, not on this disc.
    CHECK(art_lane_flange_distance(g, g.far_x, g.far_y, true) > 1.0f);
    CHECK(art_lane_flange_distance(g, g.near_x, g.near_y, false) > 1.0f);
    // A point one basis step along ey is one radius out.
    CHECK(art_lane_flange_distance(g, g.near_x + g.ey_x, g.near_y + g.ey_y, true) ==
          Approx(1.0f).margin(1e-4));
    // A flange basis with no area has no disc to measure against.
    ArtLaneGeom flat = g;
    flat.ez_x = flat.ey_x;
    flat.ez_y = flat.ey_y;
    CHECK(std::isinf(art_lane_flange_distance(flat, g.near_x, g.near_y, true)));
}
