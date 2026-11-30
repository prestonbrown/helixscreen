// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_path_geometry.h"

#include <cmath>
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

// seg_length / path_length

TEST_CASE("seg_length LINE is euclidean", "[filament-path][geometry]") {
    PathSeg s;
    s.type = PathSeg::LINE;
    s.p0 = {0.0f, 0.0f};
    s.p1 = {3.0f, 4.0f};
    REQUIRE(seg_length(s) == Catch::Approx(5.0f));
}

TEST_CASE("seg_length ARC is |sweep|*radius", "[filament-path][geometry]") {
    PathSeg s;
    s.type = PathSeg::ARC;
    s.center = {0.0f, 0.0f};
    s.radius = 10.0f;
    s.start_angle = 0.0f;
    s.sweep = PI / 2.0f; // quarter circle
    REQUIRE(seg_length(s) == Catch::Approx(10.0f * PI / 2.0f));

    // Negative sweep -> same length (uses |sweep|).
    s.sweep = -PI / 2.0f;
    REQUIRE(seg_length(s) == Catch::Approx(10.0f * PI / 2.0f));
}

TEST_CASE("path_length sums mixed segments", "[filament-path][geometry]") {
    FilamentPath p;
    p.add_line(0.0f, 0.0f, 0.0f, 10.0f);         // length 10
    p.add_arc(5.0f, 10.0f, 5.0f, PI, PI / 2.0f); // quarter arc r=5 -> 5*pi/2
    p.add_line(5.0f, 15.0f, 15.0f, 15.0f);       // length 10
    float expect = 10.0f + 5.0f * PI / 2.0f + 10.0f;
    REQUIRE(path_length(p) == Catch::Approx(expect));
}

TEST_CASE("add_line skips zero-length, add ops respect MAX_SEGS", "[filament-path][geometry]") {
    FilamentPath p;
    p.add_line(1.0f, 1.0f, 1.0f, 1.0f); // zero length -> skipped
    REQUIRE(p.count == 0);

    p.clear();
    for (int i = 0; i < FilamentPath::kMaxSegs + 5; ++i) {
        p.add_line(0.0f, static_cast<float>(i), 0.0f, static_cast<float>(i + 1));
    }
    REQUIRE(p.count == FilamentPath::kMaxSegs);
}

// path_point_at

TEST_CASE("path_point_at endpoints and clamping on a single line", "[filament-path][geometry]") {
    FilamentPath p;
    p.add_line(0.0f, 0.0f, 0.0f, 100.0f);

    PathPoint at0 = path_point_at(p, 0.0f);
    REQUIRE(at0.x == Catch::Approx(0.0f));
    REQUIRE(at0.y == Catch::Approx(0.0f));

    PathPoint atEnd = path_point_at(p, 100.0f);
    REQUIRE(atEnd.y == Catch::Approx(100.0f));

    PathPoint mid = path_point_at(p, 50.0f);
    REQUIRE(mid.y == Catch::Approx(50.0f));

    // clamp below 0
    PathPoint clampLow = path_point_at(p, -20.0f);
    REQUIRE(clampLow.y == Catch::Approx(0.0f));

    // clamp beyond total
    PathPoint clampHigh = path_point_at(p, 500.0f);
    REQUIRE(clampHigh.y == Catch::Approx(100.0f));
}

TEST_CASE("path_point_at tangent on vertical line points down", "[filament-path][geometry]") {
    FilamentPath p;
    p.add_line(0.0f, 0.0f, 0.0f, 100.0f);
    PathPoint tangent;
    path_point_at(p, 50.0f, &tangent);
    REQUIRE(tangent.x == Catch::Approx(0.0f).margin(1e-4));
    REQUIRE(tangent.y == Catch::Approx(1.0f).margin(1e-4)); // +y down
}

TEST_CASE("path_point_at on arc midpoint and tangent", "[filament-path][geometry]") {
    // Quarter arc: center (0,0), r=10, start angle 0 (point (10,0)),
    // sweep +pi/2 (clockwise on screen) -> ends at (0,10).
    FilamentPath p;
    p.add_arc(0.0f, 0.0f, 10.0f, 0.0f, PI / 2.0f);

    float total = path_length(p);
    REQUIRE(total == Catch::Approx(10.0f * PI / 2.0f));

    // Midpoint at d = total/2 -> angle pi/4 -> (10*cos45, 10*sin45).
    PathPoint tangent;
    PathPoint midp = path_point_at(p, total / 2.0f, &tangent);
    REQUIRE(midp.x == Catch::Approx(10.0f * std::cos(PI / 4.0f)));
    REQUIRE(midp.y == Catch::Approx(10.0f * std::sin(PI / 4.0f)));

    // Unit tangent.
    float tlen = std::sqrt(tangent.x * tangent.x + tangent.y * tangent.y);
    REQUIRE(tlen == Catch::Approx(1.0f).margin(1e-4));
    // At pi/4, moving clockwise (+sweep): direction = (-sin, cos) = (-0.707, 0.707).
    REQUIRE(tangent.x == Catch::Approx(-std::sin(PI / 4.0f)).margin(1e-3));
    REQUIRE(tangent.y == Catch::Approx(std::cos(PI / 4.0f)).margin(1e-3));
}

TEST_CASE("path_point_at exactly on segment boundary", "[filament-path][geometry]") {
    FilamentPath p;
    p.add_line(0.0f, 0.0f, 0.0f, 10.0f);
    p.add_line(0.0f, 10.0f, 10.0f, 10.0f);

    // boundary at d=10 should be the shared corner.
    PathPoint corner = path_point_at(p, 10.0f);
    REQUIRE(corner.x == Catch::Approx(0.0f).margin(1e-4));
    REQUIRE(corner.y == Catch::Approx(10.0f).margin(1e-4));

    // just past boundary -> moving along horizontal.
    PathPoint past = path_point_at(p, 13.0f);
    REQUIRE(past.x == Catch::Approx(3.0f));
    REQUIRE(past.y == Catch::Approx(10.0f));
}

// route_orthogonal — tangent continuity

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

TEST_CASE("route_orthogonal dx>0 full S with arcs", "[filament-path][geometry]") {
    FilamentPath p;
    route_orthogonal(p, 0.0f, 0.0f, 100.0f, 200.0f, 20.0f);

    // vertical, arc, horizontal, arc, vertical
    REQUIRE(p.count == 5);
    REQUIRE(p.segs[0].type == PathSeg::LINE);
    REQUIRE(p.segs[1].type == PathSeg::ARC);
    REQUIRE(p.segs[2].type == PathSeg::LINE);
    REQUIRE(p.segs[3].type == PathSeg::ARC);
    REQUIRE(p.segs[4].type == PathSeg::LINE);

    check_continuity_and_endpoints(p, 0.0f, 0.0f, 100.0f, 200.0f);

    // Horizontal run is at ymid.
    float ymid = 0.0f + (200.0f - 0.0f) / 2.0f;
    REQUIRE(p.segs[2].p0.y == Catch::Approx(ymid).margin(1e-3));
    REQUIRE(p.segs[2].p1.y == Catch::Approx(ymid).margin(1e-3));
}

TEST_CASE("route_orthogonal dx<0 full S with arcs", "[filament-path][geometry]") {
    FilamentPath p;
    route_orthogonal(p, 100.0f, 0.0f, 0.0f, 200.0f, 20.0f);

    REQUIRE(p.count == 5);
    check_continuity_and_endpoints(p, 100.0f, 0.0f, 0.0f, 200.0f);

    float ymid = 100.0f;
    REQUIRE(p.segs[2].p0.y == Catch::Approx(ymid).margin(1e-3));
}

TEST_CASE("route_orthogonal total length is analytic", "[filament-path][geometry]") {
    float x0 = 0, y0 = 0, x1 = 80, y1 = 200, r = 15;
    FilamentPath p;
    route_orthogonal(p, x0, y0, x1, y1, r);

    float dx = x1 - x0, dy = y1 - y0;
    float r_eff = std::min({r, std::fabs(dx) / 2.0f, dy / 2.0f});
    // verticals + horizontal + 2 quarter arcs.
    // vertical total = dy - 2*r_eff ; horizontal = |dx| - 2*r_eff ; arcs = 2*(pi/2)*r_eff
    float expect =
        (dy - 2.0f * r_eff) + (std::fabs(dx) - 2.0f * r_eff) + 2.0f * (PI / 2.0f) * r_eff;
    REQUIRE(path_length(p) == Catch::Approx(expect).margin(1e-2));
}

// route_orthogonal — clamping & degenerate cases

TEST_CASE("route_orthogonal large fillet clamped to dx/2", "[filament-path][geometry]") {
    // |dx|=40 -> r_eff capped at 20; dy=200 plenty. fillet_r=1000 huge.
    // With r==|dx|/2 the horizontal run is zero-length and is dropped, so the
    // path is vertical, arc, arc, vertical (4 segs). The fillet radius is what
    // matters: it must be clamped to 20.
    FilamentPath p;
    route_orthogonal(p, 0.0f, 0.0f, 40.0f, 200.0f, 1000.0f);
    bool found_arc = false;
    for (int i = 0; i < p.count; ++i) {
        if (p.segs[i].type == PathSeg::ARC) {
            found_arc = true;
            REQUIRE(p.segs[i].radius == Catch::Approx(20.0f).margin(1e-3));
        }
    }
    REQUIRE(found_arc);
    check_continuity_and_endpoints(p, 0.0f, 0.0f, 40.0f, 200.0f);
}

TEST_CASE("route_orthogonal large fillet clamped to dy/2", "[filament-path][geometry]") {
    // dy=30 -> r_eff capped at 15; dx=400 plenty. With r==dy/2 both verticals
    // are zero-length and dropped, leaving arc, horizontal, arc (3 segs).
    FilamentPath p;
    route_orthogonal(p, 0.0f, 0.0f, 400.0f, 30.0f, 1000.0f);
    bool found_arc = false;
    for (int i = 0; i < p.count; ++i) {
        if (p.segs[i].type == PathSeg::ARC) {
            found_arc = true;
            REQUIRE(p.segs[i].radius == Catch::Approx(15.0f).margin(1e-3));
        }
    }
    REQUIRE(found_arc);
    check_continuity_and_endpoints(p, 0.0f, 0.0f, 400.0f, 30.0f);
}

TEST_CASE("route_orthogonal narrow dx -> single vertical", "[filament-path][geometry]") {
    FilamentPath p;
    route_orthogonal(p, 10.0f, 0.0f, 11.0f, 200.0f, 20.0f); // dx=1 < 2
    REQUIRE(p.count == 1);
    REQUIRE(p.segs[0].type == PathSeg::LINE);
    REQUIRE(p.segs[0].p0.x == Catch::Approx(10.0f));
    REQUIRE(p.segs[0].p1.x == Catch::Approx(11.0f));
    REQUIRE(p.segs[0].p1.y == Catch::Approx(200.0f));
}

TEST_CASE("route_orthogonal tiny r_eff -> 45 degree jog (no arcs)", "[filament-path][geometry]") {
    // dx large enough (>=2) but dy tiny so r_eff = dy/2 < 2.
    // dy=2 -> r_eff = 1 < 2 -> jog.
    FilamentPath p;
    route_orthogonal(p, 0.0f, 0.0f, 50.0f, 2.0f, 20.0f);
    REQUIRE(p.count == 3);
    REQUIRE(p.segs[0].type == PathSeg::LINE);
    REQUIRE(p.segs[1].type == PathSeg::LINE); // diagonal
    REQUIRE(p.segs[2].type == PathSeg::LINE);
    // No arcs anywhere.
    for (int i = 0; i < p.count; ++i)
        REQUIRE(p.segs[i].type == PathSeg::LINE);
    check_positions(p, 0.0f, 0.0f, 50.0f, 2.0f);
}

TEST_CASE("route_orthogonal y1<=y0 fallback straight line", "[filament-path][geometry]") {
    FilamentPath p;
    route_orthogonal(p, 0.0f, 100.0f, 50.0f, 100.0f, 20.0f); // y1==y0
    REQUIRE(p.count == 1);
    REQUIRE(p.segs[0].type == PathSeg::LINE);
    REQUIRE(p.segs[0].p0.x == Catch::Approx(0.0f));
    REQUIRE(p.segs[0].p1.x == Catch::Approx(50.0f));

    FilamentPath p2;
    route_orthogonal(p2, 0.0f, 100.0f, 50.0f, 50.0f, 20.0f); // y1<y0
    REQUIRE(p2.count == 1);
    REQUIRE(p2.segs[0].type == PathSeg::LINE);
}

// End-to-end walk: monotonic progress, no jumps (catches angle-direction bugs)

TEST_CASE("route_orthogonal walk is smooth and monotonic (dx>0)", "[filament-path][geometry]") {
    FilamentPath p;
    route_orthogonal(p, 0.0f, 0.0f, 120.0f, 240.0f, 25.0f);
    float total = path_length(p);

    PathPoint prev = path_point_at(p, 0.0f);
    float prev_y = prev.y;
    for (float d = 2.0f; d <= total; d += 2.0f) {
        PathPoint cur = path_point_at(p, d);
        float step = dist(prev, cur);
        INFO("d=" << d << " step=" << step << " cur(" << cur.x << "," << cur.y << ")");
        REQUIRE(step < 3.0f);             // no large jumps
        REQUIRE(cur.y >= prev_y - 1e-3f); // progress downward is monotonic
        prev = cur;
        prev_y = cur.y;
    }
}

TEST_CASE("route_orthogonal walk is smooth and monotonic (dx<0)", "[filament-path][geometry]") {
    FilamentPath p;
    route_orthogonal(p, 120.0f, 0.0f, 0.0f, 240.0f, 25.0f);
    float total = path_length(p);

    PathPoint prev = path_point_at(p, 0.0f);
    float prev_y = prev.y;
    for (float d = 2.0f; d <= total; d += 2.0f) {
        PathPoint cur = path_point_at(p, d);
        float step = dist(prev, cur);
        INFO("d=" << d << " step=" << step << " cur(" << cur.x << "," << cur.y << ")");
        REQUIRE(step < 3.0f);
        REQUIRE(cur.y >= prev_y - 1e-3f);
        prev = cur;
        prev_y = cur.y;
    }
}

// route_polyline_filleted — general filleted-polyline routing

// Analytic length of a filleted polyline: sum of trimmed straight runs plus the
// arc lengths. We don't predict it; we cross-check path_length against a dense
// walk instead. These helpers verify tangency at each interior fillet.

// At every LINE->ARC and ARC->LINE joint, endpoints must coincide and tangents
// must match. route_polyline_filleted produces alternating LINE/ARC/LINE/...,
// so the generic continuity checker applies directly.

TEST_CASE("route_polyline_filleted 45-degree corner: tangency + sweep sign",
          "[filament-path][geometry]") {
    // Right turn: go right, then down-right at 45 degrees.
    // p0=(0,0) -> V=(100,0) -> p2=(150,50). Interior turn is a clockwise bend
    // on screen (heading +x then +x+y) => positive sweep.
    PathPoint pts[3] = {{0.0f, 0.0f}, {100.0f, 0.0f}, {150.0f, 50.0f}};
    FilamentPath p;
    route_polyline_filleted(p, pts, 3, 15.0f);

    // LINE, ARC, LINE.
    REQUIRE(p.count == 3);
    REQUIRE(p.segs[0].type == PathSeg::LINE);
    REQUIRE(p.segs[1].type == PathSeg::ARC);
    REQUIRE(p.segs[2].type == PathSeg::LINE);

    // Clockwise turn on screen (+x -> down-right) => positive sweep.
    REQUIRE(p.segs[1].sweep > 0.0f);

    check_continuity_and_endpoints(p, 0.0f, 0.0f, 150.0f, 50.0f);
}

TEST_CASE("route_polyline_filleted left turn yields negative sweep", "[filament-path][geometry]") {
    // Heading +x then up-right (+x,-y): counter-clockwise on screen => negative sweep.
    PathPoint pts[3] = {{0.0f, 0.0f}, {100.0f, 0.0f}, {150.0f, -50.0f}};
    FilamentPath p;
    route_polyline_filleted(p, pts, 3, 15.0f);
    REQUIRE(p.count == 3);
    REQUIRE(p.segs[1].type == PathSeg::ARC);
    REQUIRE(p.segs[1].sweep < 0.0f);
    check_continuity_and_endpoints(p, 0.0f, 0.0f, 150.0f, -50.0f);
}

TEST_CASE("route_polyline_filleted shallow (20-degree) corner: tangency",
          "[filament-path][geometry]") {
    // Shallow bend: nearly collinear, ~20 degrees of turn.
    // First leg along +x; second leg turned 20 degrees toward +y.
    float ang = 20.0f * PI / 180.0f;
    PathPoint pts[3] = {
        {0.0f, 0.0f},
        {200.0f, 0.0f},
        {200.0f + 200.0f * std::cos(ang), 0.0f + 200.0f * std::sin(ang)},
    };
    FilamentPath p;
    route_polyline_filleted(p, pts, 3, 10.0f);
    REQUIRE(p.count == 3);
    REQUIRE(p.segs[1].type == PathSeg::ARC);
    REQUIRE(p.segs[1].sweep > 0.0f);
    check_continuity_and_endpoints(p, pts[0].x, pts[0].y, pts[2].x, pts[2].y);
}

TEST_CASE("route_polyline_filleted multi-vertex mixed turns: dense walk",
          "[filament-path][geometry]") {
    // 5 waypoints, alternating turn directions.
    PathPoint pts[5] = {
        {0.0f, 0.0f}, {80.0f, 20.0f}, {160.0f, 0.0f}, {220.0f, 60.0f}, {300.0f, 40.0f},
    };
    FilamentPath p;
    route_polyline_filleted(p, pts, 5, 12.0f);

    // Endpoints and per-joint tangency.
    check_continuity_and_endpoints(p, pts[0].x, pts[0].y, pts[4].x, pts[4].y);

    float total = path_length(p);

    // Dense walk: 2px steps, no jump > 3px.
    PathPoint prev = path_point_at(p, 0.0f);
    float walk_len = 0.0f;
    for (float d = 2.0f; d <= total; d += 2.0f) {
        PathPoint cur = path_point_at(p, d);
        float step = dist(prev, cur);
        INFO("d=" << d << " step=" << step << " cur(" << cur.x << "," << cur.y << ")");
        REQUIRE(step < 3.0f);
        walk_len += step;
        prev = cur;
    }
    // The dense walk underestimates the true length: chord-vs-arc deficit on the
    // tight fillets plus the untraversed tail (loop stops at the last d <= total,
    // leaving up to one 2px step). Both shortfalls are bounded; the analytic sum
    // is path_length(total) itself. Require the walk to be within ~one step.
    REQUIRE(walk_len <= total + 1e-3f);
    REQUIRE(walk_len == Catch::Approx(total).margin(2.5f));
}

TEST_CASE("route_polyline_filleted oversized r clamped on short middle segment",
          "[filament-path][geometry]") {
    // Middle segment is short (length 20); huge fillet must clamp so trims never
    // exceed half the adjoining segment lengths and joints stay coincident.
    PathPoint pts[4] = {
        {0.0f, 0.0f},
        {100.0f, 0.0f},
        {120.0f, 0.0f},
        {120.0f, 100.0f},
    };
    // Note middle vertices (100,0) collinear with first leg; the real corner is
    // at (120,0). Use a layout with an actual short middle leg instead:
    PathPoint q[4] = {
        {0.0f, 0.0f},
        {100.0f, 0.0f},
        {110.0f, 20.0f},
        {110.0f, 120.0f},
    };
    FilamentPath p;
    route_polyline_filleted(p, q, 4, 1000.0f);
    // Must not crash, endpoints preserved, all joints coincident.
    check_continuity_and_endpoints(p, q[0].x, q[0].y, q[3].x, q[3].y);
    // Every arc radius must be positive and finite.
    for (int i = 0; i < p.count; ++i) {
        if (p.segs[i].type == PathSeg::ARC) {
            REQUIRE(p.segs[i].radius > 0.0f);
            REQUIRE(std::isfinite(p.segs[i].radius));
        }
    }
    LV_UNUSED(pts);
}

TEST_CASE("route_polyline_filleted collinear waypoint gets no fillet",
          "[filament-path][geometry]") {
    // Middle point is exactly on the line p0->p2: no arc, just a straight run.
    PathPoint pts[3] = {{0.0f, 0.0f}, {50.0f, 0.0f}, {100.0f, 0.0f}};
    FilamentPath p;
    route_polyline_filleted(p, pts, 3, 15.0f);
    for (int i = 0; i < p.count; ++i)
        REQUIRE(p.segs[i].type == PathSeg::LINE);
    // End-to-end span preserved.
    PathPoint start = seg_start_point(p.segs[0]);
    PathPoint end = seg_end_point(p.segs[p.count - 1]);
    REQUIRE(start.x == Catch::Approx(0.0f).margin(1e-3));
    REQUIRE(end.x == Catch::Approx(100.0f).margin(1e-3));
}

TEST_CASE("route_polyline_filleted duplicate waypoint preserves the corner",
          "[filament-path][geometry]") {
    // Duplicate middle point: the zero-length leg must not produce NaNs AND must
    // not let the following real corner be cut. The path is an L from (0,0) along
    // +x to (100,0) then down to (100,100) — it must hug the corner at (100,0),
    // NOT shortcut as a single (0,0)->(100,100) diagonal.
    PathPoint pts[4] = {{0.0f, 0.0f}, {100.0f, 0.0f}, {100.0f, 0.0f}, {100.0f, 100.0f}};
    FilamentPath p;
    route_polyline_filleted(p, pts, 4, 15.0f);

    // Endpoints land where requested. (The duplicate vertex destroys the turn
    // info needed to insert a fillet, so the corner stays sharp — tangent
    // continuity is NOT asserted here; that's the acceptable degenerate-input
    // outcome. The non-duplicate 3-point case fillets normally, covered above.)
    REQUIRE(p.count >= 1);
    PathPoint start = seg_start_point(p.segs[0]);
    PathPoint end = seg_end_point(p.segs[p.count - 1]);
    REQUIRE(start.x == Catch::Approx(0.0f).margin(1e-3));
    REQUIRE(start.y == Catch::Approx(0.0f).margin(1e-3));
    REQUIRE(end.x == Catch::Approx(100.0f).margin(1e-3));
    REQUIRE(end.y == Catch::Approx(100.0f).margin(1e-3));
    // Position continuity at every joint (no gaps).
    for (int i = 0; i + 1 < p.count; ++i)
        REQUIRE(dist(seg_end_point(p.segs[i]), seg_start_point(p.segs[i + 1])) < 1e-3f);
    for (int i = 0; i < p.count; ++i) {
        if (p.segs[i].type == PathSeg::ARC) {
            REQUIRE(std::isfinite(p.segs[i].radius));
            REQUIRE(std::isfinite(p.segs[i].sweep));
        }
    }

    // The path must pass close to the corner (100,0). A corner-cutting diagonal
    // would stay ~70px away from it at its nearest sample; the filleted L hugs it
    // to within the fillet radius. Sample along arc length and take the minimum
    // distance to the corner.
    float total = path_length(p);
    float min_to_corner = 1e9f;
    const int kSamples = 200;
    for (int i = 0; i <= kSamples; ++i) {
        PathPoint at = path_point_at(p, total * (float)i / (float)kSamples);
        float dx = at.x - 100.0f;
        float dy = at.y - 0.0f;
        float d = std::sqrt(dx * dx + dy * dy);
        if (d < min_to_corner)
            min_to_corner = d;
    }
    // 90-degree corner with r=15: nearest approach is r*(sqrt2 - 1) ~ 6.2px.
    // Allow margin; a cut corner would be ~70px away, so this cleanly fails it.
    REQUIRE(min_to_corner < 20.0f);
}

TEST_CASE("route_polyline_filleted two-point degenerate is a single line",
          "[filament-path][geometry]") {
    PathPoint pts[2] = {{0.0f, 0.0f}, {100.0f, 50.0f}};
    FilamentPath p;
    route_polyline_filleted(p, pts, 2, 15.0f);
    REQUIRE(p.count == 1);
    REQUIRE(p.segs[0].type == PathSeg::LINE);
}

// build_merge_bus: every lane drops onto one shared bus and runs along it into the hub

// With an 8 px fillet a corner keeps a 12 px leg and a lane drops 18 px onto the bus.

namespace {
// True when @p p lies on the line through (x0, y0) with slope @p k.
bool on_line(const PathPoint& p, float x0, float y0, float k) {
    return std::fabs(p.y - (y0 + k * (p.x - x0))) < 1e-3f;
}
} // namespace

TEST_CASE("build_merge_bus level outlets: a flat bus a drop below them into the hub's center",
          "[filament-path][geometry][bus]") {
    MergeLaneIn in[4] = {{20.0f, 0.0f}, {60.0f, 0.0f}, {140.0f, 0.0f}, {180.0f, 0.0f}};
    CHECK(merge_bus_slope(in, 4) == 0.0f);
    CHECK(merge_bus_y_at(in, 4, 100.0f, 8.0f) == Catch::Approx(18.0f));
    CHECK(merge_bus_hub_top(in, 4, 100.0f, 8.0f) == Catch::Approx(30.0f));
    MergeLaneOut out[4];
    build_merge_bus(in, 4, /*hub_cx=*/100.0f, /*hub_top=*/30.0f, /*fillet_r=*/8.0f, out);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(out[i].pts[0].x == in[i].slot_x);
        CHECK(out[i].pts[0].y == 0.0f);
        CHECK(out[i].pts[1].x == in[i].slot_x);
        CHECK(out[i].pts[1].y == Catch::Approx(18.0f));
        CHECK(out[i].pts[2].x == 100.0f);
        CHECK(out[i].pts[2].y == Catch::Approx(18.0f));
        CHECK(out[i].pts[3].x == 100.0f);
        CHECK(out[i].pts[3].y == 30.0f);
    }
}

TEST_CASE("build_merge_bus stepped outlets: the bus follows their slope, every drop equal",
          "[filament-path][geometry][bus]") {
    // Outlets stepping down a unit's slanted edge, 0.25 px per px.
    MergeLaneIn in[4] = {{20.0f, 0.0f}, {60.0f, 10.0f}, {100.0f, 20.0f}, {140.0f, 30.0f}};
    CHECK(merge_bus_slope(in, 4) == Catch::Approx(0.25f));
    // Two lanes either side of the hub at x = 80.
    MergeLaneOut out[4];
    const float hub_top = merge_bus_hub_top(in, 4, 80.0f, 8.0f);
    CHECK(hub_top == Catch::Approx(45.0f));
    build_merge_bus(in, 4, 80.0f, hub_top, 8.0f, out);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(out[i].pts[1].x == in[i].slot_x);
        CHECK(out[i].pts[1].y - out[i].pts[0].y == Catch::Approx(18.0f));
        CHECK(on_line(out[i].pts[1], 20.0f, 18.0f, 0.25f));
        CHECK(on_line(out[i].pts[2], 20.0f, 18.0f, 0.25f));
        CHECK(out[i].pts[2].x == 80.0f);
        CHECK(out[i].pts[3].x == 80.0f);
        CHECK(out[i].pts[3].y - out[i].pts[2].y == Catch::Approx(12.0f));
    }
    // Left of the hub a lane runs down the bus to it, right of it up the bus.
    CHECK(out[0].pts[2].y > out[0].pts[1].y);
    CHECK(out[3].pts[2].y < out[3].pts[1].y);
}

TEST_CASE("build_merge_bus one lane drops straight in over the hub, jogs over to one beside it",
          "[filament-path][geometry][bus]") {
    MergeLaneIn in[1] = {{50.0f, 5.0f}};
    CHECK(merge_bus_slope(in, 1) == 0.0f);
    MergeLaneOut out[1];
    build_merge_bus(in, 1, 50.0f, 100.0f, 8.0f, out);
    for (const PathPoint& p : out[0].pts)
        CHECK(p.x == 50.0f);
    CHECK(out[0].pts[3].y == 100.0f);

    build_merge_bus(in, 1, 80.0f, 100.0f, 8.0f, out);
    CHECK(out[0].pts[1].y == Catch::Approx(23.0f));
    CHECK(out[0].pts[2].x == 80.0f);
    CHECK(out[0].pts[2].y == Catch::Approx(23.0f));
}

TEST_CASE("build_merge_bus eight lanes share one bus end over the hub",
          "[filament-path][geometry][bus]") {
    MergeLaneIn in[8];
    for (int i = 0; i < 8; ++i)
        in[i] = {10.0f + 50.0f * (float)i, 5.0f * (float)i};
    CHECK(merge_bus_slope(in, 8) == Catch::Approx(0.1f));
    MergeLaneOut out[8];
    build_merge_bus(in, 8, 185.0f, 60.0f, 8.0f, out);
    for (int i = 0; i < 8; ++i) {
        CAPTURE(i);
        CHECK(out[i].pts[1].y - out[i].pts[0].y == Catch::Approx(18.0f));
        CHECK(out[i].pts[2].x == out[0].pts[2].x);
        CHECK(out[i].pts[2].y == out[0].pts[2].y);
    }
    CHECK(out[0].pts[2].y == Catch::Approx(18.0f + 0.1f * 175.0f));
}

namespace {
// Each waypoint at or below the one before it: the route never climbs.
bool descends(const MergeLaneOut& o) {
    for (int k = 1; k < 4; ++k)
        if (o.pts[k].y < o.pts[k - 1].y)
            return false;
    return true;
}
} // namespace

TEST_CASE("build_merge_bus never climbs back to a hub that stands too high",
          "[filament-path][geometry][bus]") {
    MergeLaneIn level[3] = {{0.0f, 0.0f}, {50.0f, 0.0f}, {100.0f, 0.0f}};
    MergeLaneOut out[3];
    SECTION("room for the hub's leg: the drops shorten, the bus stays a leg over the hub") {
        build_merge_bus(level, 3, 50.0f, 24.0f, 8.0f, out);
        for (int i = 0; i < 3; ++i) {
            CAPTURE(i);
            CHECK(descends(out[i]));
            CHECK(out[i].pts[1].y == Catch::Approx(12.0f));
            CHECK(out[i].pts[2].y == Catch::Approx(12.0f));
            CHECK(out[i].pts[3].y == 24.0f);
        }
    }
    SECTION("a hub over the lanes' own row: the bus runs along that row and ends there") {
        build_merge_bus(level, 3, 50.0f, -5.0f, 8.0f, out);
        for (int i = 0; i < 3; ++i) {
            CAPTURE(i);
            CHECK(descends(out[i]));
            CHECK(out[i].pts[1].y == 0.0f);
            CHECK(out[i].pts[2].y == 0.0f);
        }
    }
    SECTION("a sloped bus is pulled up whole: its end over the hub stays on its line") {
        MergeLaneIn stepped[2] = {{0.0f, 0.0f}, {100.0f, 20.0f}};
        build_merge_bus(stepped, 2, 50.0f, 30.0f, 8.0f, out);
        for (int i = 0; i < 2; ++i) {
            CAPTURE(i);
            CHECK(out[i].pts[1].y >= out[i].pts[0].y);
            CHECK(on_line(out[i].pts[1], 0.0f, out[0].pts[1].y, 0.2f));
            CHECK(on_line(out[i].pts[2], 0.0f, out[0].pts[1].y, 0.2f));
            CHECK(out[i].pts[3].y - out[i].pts[2].y == Catch::Approx(12.0f));
        }
    }
}

TEST_CASE("build_merge_bus lowers the whole bus for a lane below the outer two",
          "[filament-path][geometry][bus]") {
    // Lane 1 starts 25 px below the line through lanes 0 and 2 (slope 0.1).
    MergeLaneIn in[3] = {{0.0f, 0.0f}, {50.0f, 30.0f}, {100.0f, 10.0f}};
    MergeLaneOut out[3];
    build_merge_bus(in, 3, 50.0f, 100.0f, 8.0f, out);
    // Every lane on one line, lane 1 dropping the full 18 px, the others more.
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        CHECK(on_line(out[i].pts[1], 0.0f, 43.0f, 0.1f));
        CHECK(out[i].pts[1].y - out[i].pts[0].y >= 18.0f - 1e-3f);
    }
    CHECK(out[1].pts[1].y - out[1].pts[0].y == Catch::Approx(18.0f));
    // A load band's room holds for that lane too.
    build_merge_bus(in, 3, 50.0f, 100.0f, 8.0f, out, /*min_drop=*/24.0f);
    CHECK(out[1].pts[1].y - out[1].pts[0].y == Catch::Approx(24.0f));
}

TEST_CASE("build_merge_junction: lanes end at the hub's near side face, on the bus through it",
          "[filament-path][geometry][bus]") {
    // Slope 0.25, down to the right; the hub 40 x 20 centered at (80, 60).
    MergeLaneIn in[4] = {{20.0f, 0.0f}, {60.0f, 10.0f}, {100.0f, 20.0f}, {140.0f, 30.0f}};
    const MergeHub hub{80.0f, 60.0f, 20.0f, 10.0f};
    MergeLaneOut out[4];
    build_merge_junction(in, 4, hub, out);
    // The bus is the line at the lanes' slope through the hub's center: 45 below the starts.
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(out[i].pts[0].x == in[i].slot_x);
        CHECK(out[i].pts[0].y == in[i].start_y);
        CHECK(out[i].pts[1].x == in[i].slot_x);
        CHECK(out[i].pts[1].y - out[i].pts[0].y == Catch::Approx(45.0f));
        CHECK(on_line(out[i].pts[1], 80.0f, 60.0f, 0.25f));
        CHECK(on_line(out[i].pts[2], 80.0f, 60.0f, 0.25f));
        CHECK(out[i].pts[3].x == 80.0f);
        CHECK(out[i].pts[3].y == Catch::Approx(60.0f));
    }
    // Left lanes at the left face, right lanes at the right face, each at the face's middle.
    CHECK(out[0].pts[2].x == 60.0f);
    CHECK(out[1].pts[2].x == 60.0f);
    CHECK(out[2].pts[2].x == 100.0f);
    CHECK(out[3].pts[2].x == 100.0f);
    CHECK(out[0].pts[2].y == Catch::Approx(55.0f));
    CHECK(out[3].pts[2].y == Catch::Approx(65.0f));
}

TEST_CASE("build_merge_junction: a lane over the hub drops into its sheared top edge",
          "[filament-path][geometry][bus]") {
    MergeLaneIn in[3] = {{20.0f, 0.0f}, {84.0f, 16.0f}, {140.0f, 30.0f}};
    const MergeHub hub{80.0f, 60.0f, 20.0f, 10.0f, 0.25f};
    MergeLaneOut out[3];
    build_merge_junction(in, 3, hub, out);
    CHECK(out[1].pts[1].x == 84.0f);
    CHECK(out[1].pts[2].x == 84.0f);
    CHECK(out[1].pts[2].y == Catch::Approx(merge_hub_edge_y(hub, 0.25f, 84.0f, -1)));
    CHECK(out[1].pts[2].y == Catch::Approx(51.0f));
    CHECK(out[1].pts[1].y > out[1].pts[0].y);
    CHECK(out[1].pts[1].y < out[1].pts[2].y);
}

TEST_CASE("build_merge_junction: a level bus gives the flat box's faces",
          "[filament-path][geometry][bus]") {
    MergeLaneIn in[2] = {{0.0f, 5.0f}, {100.0f, 5.0f}};
    const MergeHub hub{50.0f, 40.0f, 15.0f, 8.0f};
    MergeLaneOut out[2];
    build_merge_junction(in, 2, hub, out);
    CHECK(merge_bus_slope(in, 2) == 0.0f);
    CHECK(merge_hub_edge_y(hub, 0.0f, 35.0f, -1) == 32.0f);
    CHECK(merge_hub_edge_y(hub, 0.0f, 65.0f, 1) == 48.0f);
    CHECK(out[0].pts[2].x == 35.0f);
    CHECK(out[1].pts[2].x == 65.0f);
    CHECK(out[0].pts[2].y == 40.0f);
    CHECK(out[1].pts[2].y == 40.0f);
}

TEST_CASE("build_merge_junction never climbs back to a hub over the lanes' row",
          "[filament-path][geometry][bus]") {
    MergeLaneIn in[3] = {{0.0f, 20.0f}, {50.0f, 20.0f}, {100.0f, 20.0f}};
    const MergeHub hub{50.0f, 5.0f, 10.0f, 6.0f};
    MergeLaneOut out[3];
    build_merge_junction(in, 3, hub, out);
    for (int i = 0; i < 3; ++i) {
        CAPTURE(i);
        CHECK(out[i].pts[1].y >= out[i].pts[0].y);
        CHECK(out[i].pts[2].y >= out[i].pts[0].y);
    }
    // The bus runs along the lanes' own row.
    CHECK(out[0].pts[2].y == 20.0f);
}

TEST_CASE("merge_bus_slope: lanes in one column, or none, lie flat",
          "[filament-path][geometry][bus]") {
    MergeLaneIn stacked[2] = {{40.0f, 0.0f}, {40.0f, 30.0f}};
    CHECK(merge_bus_slope(stacked, 2) == 0.0f);
    CHECK(merge_bus_slope(nullptr, 0) == 0.0f);
}

// dash_polyline: one dash phase along the whole path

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

// Arc length from the path's start to @p q, a point on one of its segments.
float arc_length_at(const PathPoint* pts, int n, const PathPoint& q) {
    float before = 0.0f;
    for (int i = 0; i + 1 < n; ++i) {
        const float seg_len = dist(pts[i], pts[i + 1]);
        if (dist(pts[i], q) + dist(q, pts[i + 1]) <= seg_len + 1e-3f)
            return before + dist(pts[i], q);
        before += seg_len;
    }
    return -1.0f;
}

} // namespace

TEST_CASE("dash_polyline an L cuts dashes of the set length and clips the last at the end",
          "[filament-path][geometry][dash]") {
    const PathPoint pts[3] = {{0, 0}, {43, 0}, {43, 47}}; // 43 across then 47 down
    const auto d = dash_polyline(pts, 3, 6.0f, 4.0f);
    // Period 10 over 90 of path: dashes start at 0,10,...,80; the last is 6 long and ends at 86.
    REQUIRE(dash_count(d) == 9);
    for (int i = 0; i < 9; ++i) {
        CAPTURE(i);
        CHECK(dash_length(d, i) == Catch::Approx(6.0f));
    }
    // The dash that straddles the corner (40..46, the corner at 43) is two pieces meeting there.
    int straddling = 0;
    for (const DashPiece& p : d)
        straddling += p.dash == 4 ? 1 : 0;
    CHECK(straddling == 2);
}

TEST_CASE("dash_polyline the last dash is clipped where the path ends",
          "[filament-path][geometry][dash]") {
    const PathPoint pts[3] = {{0, 0}, {50, 0}, {50, 34}}; // 84: the ninth dash covers 80..84
    const auto d = dash_polyline(pts, 3, 6.0f, 4.0f);
    REQUIRE(dash_count(d) == 9);
    CHECK(dash_length(d, 8) == Catch::Approx(4.0f));
    CHECK(d.back().b.x == Catch::Approx(50.0f));
    CHECK(d.back().b.y == Catch::Approx(34.0f));
}

TEST_CASE("dash_polyline the phase carries across every bend of a three-segment path",
          "[filament-path][geometry][dash]") {
    const PathPoint pts[4] = {{0, 0}, {13, 0}, {13, 21}, {40, 21}}; // 13 + 21 + 27 = 61
    const auto d = dash_polyline(pts, 4, 5.0f, 3.0f);
    // Dash k covers [8k, 8k+5] by arc length: every piece's ends sit on that pattern, so no
    // gap restarts at a corner.
    REQUIRE(dash_count(d) == 8); // 0..56 starts, the last (56..61) ends with the path
    for (const DashPiece& p : d) {
        const float s0 = arc_length_at(pts, 4, p.a);
        const float s1 = arc_length_at(pts, 4, p.b);
        CAPTURE(p.dash);
        REQUIRE(s0 >= 0.0f);
        REQUIRE(s1 >= 0.0f);
        CHECK(s0 >= 8.0f * (float)p.dash - 1e-3f);
        CHECK(s1 <= 8.0f * (float)p.dash + 5.0f + 1e-3f);
    }
    for (int i = 0; i < 8; ++i)
        CHECK(dash_length(d, i) == Catch::Approx(5.0f));
    // The gap that spans the first bend (13) is 3 long, not restarted: dash 1 spans 8..13 and
    // dash 2 starts at 16, 3 down the second segment.
    bool found = false;
    for (const DashPiece& p : d)
        if (p.dash == 2) {
            CHECK(p.a.x == Catch::Approx(13.0f));
            CHECK(p.a.y == Catch::Approx(3.0f));
            found = true;
            break;
        }
    CHECK(found);
}

TEST_CASE("dash_polyline a path shorter than one dash yields one partial dash",
          "[filament-path][geometry][dash]") {
    const PathPoint pts[2] = {{10, 10}, {10, 13}};
    const auto d = dash_polyline(pts, 2, 6.0f, 4.0f);
    REQUIRE(d.size() == 1);
    CHECK(d[0].a.x == Catch::Approx(10.0f));
    CHECK(d[0].a.y == Catch::Approx(10.0f));
    CHECK(d[0].b.y == Catch::Approx(13.0f));
}

TEST_CASE("dash_polyline degenerate input gives nothing", "[filament-path][geometry][dash]") {
    const PathPoint one[1] = {{0, 0}};
    const PathPoint same[2] = {{5, 5}, {5, 5}};
    const PathPoint two[2] = {{0, 0}, {10, 0}};
    CHECK(dash_polyline(one, 1, 6.0f, 4.0f).empty());
    CHECK(dash_polyline(same, 2, 6.0f, 4.0f).empty());
    CHECK(dash_polyline(two, 2, 0.0f, 4.0f).empty());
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
