// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Where a baked unit drawing's spools stand, from the lane geometry the bake records.

#include "ams_unit_shell.h"
#include "unit_art_geometry.h"

#include <algorithm>
#include <cmath>

#include "../catch_amalgamated.hpp"

using namespace helix::ui::tray;
using Catch::Approx;

TEST_CASE("unit art geometry: wound filament shrinks linearly from full to the core",
          "[unit-art][geometry]") {
    CHECK(wound_radius(0.25f, 0.93f, 1.0f) == Approx(0.93f));
    CHECK(wound_radius(0.25f, 0.93f, 0.0f) == Approx(0.25f));
    CHECK(wound_radius(0.25f, 0.93f, 0.5f) == Approx(0.59f));
    CHECK(wound_radius(0.25f, 0.93f, 1.5f) == Approx(0.93f));
    CHECK(wound_radius(0.25f, 0.93f, -1.0f) == Approx(0.25f));
}

TEST_CASE("unit art geometry: the bake records every spool unit's lanes", "[unit-art][geometry]") {
    for (const char* id : {"box_turtle", "ace_pro", "ams_2_pro", "qidi_box", "cfs"}) {
        CAPTURE(id);
        const UnitArtGeom* geom = unit_art_geometry(id, 4);
        REQUIRE(geom != nullptr);
        CHECK(geom->aspect > 0.5f);
        for (int i = 0; i < 4; ++i) {
            const ArtLaneGeom& g = geom->lane[i];
            CAPTURE(i);
            CHECK(g.core < g.wound);
            // The spool and its outlet sit inside what the drawing covers.
            CHECK(g.box_x0 >= geom->drawn[0] - 0.01f);
            CHECK(g.box_x1 <= geom->drawn[2] + 0.01f);
            CHECK(g.outlet_y > g.box_y0);
            CHECK(g.outlet_y <= geom->drawn[3] + 0.01f);
            if (i > 0)
                CHECK(geom->lane[i - 1].box_x0 < g.box_x0);
        }
    }
    // A selector rail draws no spools, and no unit is baked past the lanes it is built with.
    CHECK(unit_art_geometry("ercf_rail", 6) == nullptr);
    CHECK(unit_art_geometry("box_turtle", 7) != nullptr);
    CHECK(unit_art_geometry("box_turtle", 9) == nullptr);
}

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
            float prev_x = -1.0f;
            for (int i = 0; i < n; ++i) {
                const ArtLaneGeom& g = geom->lane[i];
                CAPTURE(i);
                REQUIRE(g.prep_n >= 3);
                float x0 = 1.0f, x1 = 0.0f, y0 = 1.0f, y1 = 0.0f, cx = 0.0f;
                for (int k = 0; k < g.prep_n; ++k) {
                    x0 = std::min(x0, g.prep[2 * k]);
                    x1 = std::max(x1, g.prep[2 * k]);
                    y0 = std::min(y0, g.prep[2 * k + 1]);
                    y1 = std::max(y1, g.prep[2 * k + 1]);
                    cx += g.prep[2 * k] / (float)g.prep_n;
                }
                // A small part of its own lane: inside the drawing, narrower than its spool,
                // and in lane order across the unit.
                CHECK(x0 >= geom->drawn[0]);
                CHECK(x1 <= geom->drawn[2]);
                CHECK(y0 >= geom->drawn[1]);
                CHECK(y1 <= geom->drawn[3]);
                CHECK(x1 - x0 < g.box_x1 - g.box_x0);
                CHECK(cx > prev_x);
                prev_x = cx;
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

namespace {
/// The point @p radius flange radii from the end of @p g's axis, straight out along it
/// (past the near flange when @p near_end, else past the far one).
void off_end(const ArtLaneGeom& g, bool near_end, float radius, float& x, float& y) {
    const float det = g.ey_x * g.ez_y - g.ey_y * g.ez_x;
    const float ax = g.near_x - g.far_x, ay = g.near_y - g.far_y;
    // The axis in the flange basis, where discs are circles.
    const float u = (ax * g.ez_y - ay * g.ez_x) / det, v = (g.ey_x * ay - g.ey_y * ax) / det;
    const float len = std::hypot(u, v), s = near_end ? radius / len : -radius / len;
    x = (near_end ? g.near_x : g.far_x) + s * (u * g.ey_x + v * g.ez_x);
    y = (near_end ? g.near_y : g.far_y) + s * (u * g.ey_y + v * g.ez_y);
}
} // namespace

TEST_CASE("unit art geometry: a spool is every flange disc between its two flanges",
          "[unit-art][geometry]") {
    const ArtLaneGeom& g = unit_art_geometry("box_turtle", 4)->lane[1];
    CHECK(art_lane_distance(g, g.far_x, g.far_y) == Approx(0.0f).margin(1e-5));
    CHECK(art_lane_distance(g, g.near_x, g.near_y) == Approx(0.0f).margin(1e-5));
    // Every point of a flange's disc is on the spool.
    const float mx = (g.far_x + g.near_x) / 2, my = (g.far_y + g.near_y) / 2;
    CHECK(art_lane_distance(g, mx + g.ez_x, my + g.ez_y) <= 1.0f + 1e-4f);
    CHECK(art_lane_distance(g, g.near_x + 0.5f * g.ey_x, g.near_y + 0.5f * g.ey_y) <= 0.5f + 1e-4f);
    // Straight out past either end the distance is how far out.
    float x, y;
    off_end(g, true, 0.7f, x, y);
    CHECK(art_lane_distance(g, x, y) == Approx(0.7f).margin(1e-4));
    off_end(g, false, 1.3f, x, y);
    CHECK(art_lane_distance(g, x, y) == Approx(1.3f).margin(1e-4));

    // Coverage is whole inside, none outside, and half on the edge.
    const float k = art_lane_px_per_unit(g, 300.0f);
    CHECK(k > 1.0f);
    CHECK(art_lane_coverage(g, mx, my, 0.5f, k) == Approx(1.0f));
    off_end(g, true, 0.9f, x, y);
    CHECK(art_lane_coverage(g, x, y, 0.5f, k) == Approx(0.0f));
    off_end(g, true, 0.5f, x, y);
    CHECK(art_lane_coverage(g, x, y, 0.5f, k) == Approx(0.5f).margin(1e-3));
}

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

TEST_CASE("unit art geometry: a face turned positively carries its front edge down",
          "[unit-art][spool_spin]") {
    // A quarter turn from the back toward up: the front edge (u = -1) now shows what stood at
    // the top, so the top has come down to the front.
    float u = 0, v = 0;
    flange_unturn(flange_turn(90.0f), -1.0f, 0.0f, u, v);
    CHECK(u == Approx(0.0f).margin(1e-5));
    CHECK(v == Approx(1.0f).margin(1e-5));
    flange_unturn(flange_turn(-90.0f), -1.0f, 0.0f, u, v);
    CHECK(v == Approx(-1.0f).margin(1e-5));
}
