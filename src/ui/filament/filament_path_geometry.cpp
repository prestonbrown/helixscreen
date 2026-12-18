// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_path_geometry.h"

#include <algorithm>
#include <cmath>

namespace helix {
namespace ui {
namespace pathgeo {

namespace {
constexpr float PI = 3.14159265358979323846f;
constexpr float kHalfPi = PI / 2.0f;

// Minimum horizontal offset before we bother routing around a corner.
constexpr float kMinDx = 2.0f;
// Minimum effective fillet radius before arcs are worthwhile.
constexpr float kMinFillet = 2.0f;
// Extra straight room (px) reserved on each leg adjoining a merge-bus corner,
// on top of the fillet radius itself. route_polyline_filleted clamps the fillet
// trim to half the shorter adjoining leg, so a leg of length >= fillet_r + slack
// guarantees the corner can sweep at (close to) the full radius instead of
// collapsing to a starved arc or a sharp miter.
constexpr float kFilletSlack = 4.0f;
// A lane drops this many fillet legs below its start onto the bus: a leg for the corner at
// each end and half of one between them, so the drop still reads as a straight run.
constexpr float kBusDropLegs = 1.5f;
} // namespace

void FilamentPath::add_line(float x0, float y0, float x1, float y1) {
    if (count >= kMaxSegs)
        return;
    // Skip zero-length lines.
    float dx = x1 - x0;
    float dy = y1 - y0;
    if (dx * dx + dy * dy <= 0.0f)
        return;
    PathSeg& s = segs[count++];
    s.type = PathSeg::LINE;
    s.p0 = {x0, y0};
    s.p1 = {x1, y1};
    s.center = {0.0f, 0.0f};
    s.radius = 0.0f;
    s.start_angle = 0.0f;
    s.sweep = 0.0f;
}

void FilamentPath::add_arc(float cx, float cy, float r, float a0, float sweep) {
    if (count >= kMaxSegs)
        return;
    PathSeg& s = segs[count++];
    s.type = PathSeg::ARC;
    s.center = {cx, cy};
    s.radius = r;
    s.start_angle = a0;
    s.sweep = sweep;
    // p0/p1 left as defaults for ARC; consumers use center/angle.
    s.p0 = {cx + r * std::cos(a0), cy + r * std::sin(a0)};
    s.p1 = {cx + r * std::cos(a0 + sweep), cy + r * std::sin(a0 + sweep)};
}

void FilamentPath::clear() {
    count = 0;
}

float seg_length(const PathSeg& s) {
    if (s.type == PathSeg::LINE) {
        float dx = s.p1.x - s.p0.x;
        float dy = s.p1.y - s.p0.y;
        return std::sqrt(dx * dx + dy * dy);
    }
    return std::fabs(s.sweep) * s.radius;
}

void translate_path(FilamentPath& p, float dx, float dy) {
    for (int i = 0; i < p.count; ++i) {
        PathSeg& s = p.segs[i];
        s.p0.x += dx;
        s.p0.y += dy;
        s.p1.x += dx;
        s.p1.y += dy;
        s.center.x += dx;
        s.center.y += dy;
    }
}

float path_length(const FilamentPath& p) {
    float total = 0.0f;
    for (int i = 0; i < p.count; ++i)
        total += seg_length(p.segs[i]);
    return total;
}

void split_path(const FilamentPath& p, float d, FilamentPath& head, FilamentPath& tail) {
    head.clear();
    tail.clear();
    float accum = 0.0f;
    for (int i = 0; i < p.count; ++i) {
        const PathSeg& s = p.segs[i];
        const float len = seg_length(s);
        if (accum + len <= d) {
            head.segs[head.count++] = s;
        } else if (accum >= d) {
            tail.segs[tail.count++] = s;
        } else {
            const float into = d - accum;
            if (s.type == PathSeg::LINE) {
                const float t = into / len;
                const PathPoint cut{s.p0.x + (s.p1.x - s.p0.x) * t, s.p0.y + (s.p1.y - s.p0.y) * t};
                head.add_line(s.p0.x, s.p0.y, cut.x, cut.y);
                tail.add_line(cut.x, cut.y, s.p1.x, s.p1.y);
            } else {
                const float sgn = (s.sweep >= 0.0f) ? 1.0f : -1.0f;
                const float a = sgn * into / s.radius;
                head.add_arc(s.center.x, s.center.y, s.radius, s.start_angle, a);
                tail.add_arc(s.center.x, s.center.y, s.radius, s.start_angle + a, s.sweep - a);
            }
        }
        accum += len;
    }
}

float path_project(const FilamentPath& p, PathPoint q, float* dist_out) {
    float best_d = 0.0f;
    float best = INFINITY;
    float accum = 0.0f;
    for (int i = 0; i < p.count; ++i) {
        const PathSeg& s = p.segs[i];
        const float len = seg_length(s);
        float into = 0.0f;
        if (s.type == PathSeg::LINE) {
            const float dx = s.p1.x - s.p0.x;
            const float dy = s.p1.y - s.p0.y;
            if (len > 0.0f)
                into = std::clamp(((q.x - s.p0.x) * dx + (q.y - s.p0.y) * dy) / len, 0.0f, len);
        } else if (s.radius > 0.0f) {
            // Turn from the start angle to q, in the sweep's direction, in [0, 2pi).
            const float sgn = (s.sweep >= 0.0f) ? 1.0f : -1.0f;
            constexpr float two_pi = 6.28318530718f;
            float turn = sgn * (std::atan2(q.y - s.center.y, q.x - s.center.x) - s.start_angle);
            turn = std::fmod(turn, two_pi);
            if (turn < 0.0f)
                turn += two_pi;
            const float span = std::fabs(s.sweep);
            if (turn <= span) {
                into = turn * s.radius;
            } else {
                // Past the arc: whichever end it wraps nearer to.
                into = (turn - span < two_pi - turn) ? len : 0.0f;
            }
        }
        const PathPoint at = path_point_at(p, accum + into);
        const float dist = std::hypot(q.x - at.x, q.y - at.y);
        if (dist < best) {
            best = dist;
            best_d = accum + into;
        }
        accum += len;
    }
    if (dist_out)
        *dist_out = p.count > 0 ? best : 0.0f;
    return best_d;
}

PathPoint path_point_at(const FilamentPath& p, float d, PathPoint* tangent_out) {
    if (p.count <= 0) {
        if (tangent_out)
            *tangent_out = {0.0f, 0.0f};
        return {0.0f, 0.0f};
    }

    float total = path_length(p);
    if (d < 0.0f)
        d = 0.0f;
    if (d > total)
        d = total;

    float accum = 0.0f;
    for (int i = 0; i < p.count; ++i) {
        const PathSeg& s = p.segs[i];
        float len = seg_length(s);
        // Use the last segment for the trailing boundary so d == total resolves
        // to the final endpoint rather than falling through.
        bool last = (i == p.count - 1);
        if (d <= accum + len || last) {
            float into = d - accum;
            if (into < 0.0f)
                into = 0.0f;
            if (into > len)
                into = len;

            if (s.type == PathSeg::LINE) {
                float t = (len > 0.0f) ? (into / len) : 0.0f;
                PathPoint pt{s.p0.x + (s.p1.x - s.p0.x) * t, s.p0.y + (s.p1.y - s.p0.y) * t};
                if (tangent_out) {
                    float dx = s.p1.x - s.p0.x;
                    float dy = s.p1.y - s.p0.y;
                    float l = std::sqrt(dx * dx + dy * dy);
                    *tangent_out = (l > 0.0f) ? PathPoint{dx / l, dy / l} : PathPoint{0.0f, 0.0f};
                }
                return pt;
            }

            // ARC: angle advances at unit rate per centerline arc length.
            float sgn = (s.sweep >= 0.0f) ? 1.0f : -1.0f;
            float angle = s.start_angle + sgn * (s.radius > 0.0f ? into / s.radius : 0.0f);
            PathPoint pt{s.center.x + s.radius * std::cos(angle),
                         s.center.y + s.radius * std::sin(angle)};
            if (tangent_out) {
                // Forward tangent = d/dt of (cos,sin) scaled by sweep sign, unit length.
                *tangent_out = {-std::sin(angle) * sgn, std::cos(angle) * sgn};
            }
            return pt;
        }
        accum += len;
    }

    // Unreachable (last-segment branch handles d == total), but be defensive.
    const PathSeg& s = p.segs[p.count - 1];
    if (tangent_out)
        *tangent_out = {0.0f, 0.0f};
    // p1 is the segment endpoint for both LINE and ARC (add_arc precomputes the
    // ARC's end point into p1), so it's the correct trailing point either way.
    return s.p1;
}

void route_orthogonal(FilamentPath& out, float x0, float y0, float x1, float y1, float fillet_r) {
    float dx = x1 - x0;
    float dy = y1 - y0;

    // Defensive fallback: not strictly going down.
    if (dy <= 0.0f) {
        out.add_line(x0, y0, x1, y1);
        return;
    }

    // Negligible horizontal offset: a single vertical run.
    if (std::fabs(dx) < kMinDx) {
        out.add_line(x0, y0, x1, y1);
        return;
    }

    float dir = (dx > 0.0f) ? 1.0f : -1.0f;
    float r_eff = std::min({fillet_r, std::fabs(dx) / 2.0f, dy / 2.0f});

    // Fillet too small to draw meaningful arcs: 45-degree jog (3 straight lines).
    if (r_eff < kMinFillet) {
        float y_a = y0 + dy / 3.0f;
        float y_b = y0 + 2.0f * dy / 3.0f;
        out.add_line(x0, y0, x0, y_a);  // vertical
        out.add_line(x0, y_a, x1, y_b); // diagonal
        out.add_line(x1, y_b, x1, y1);  // vertical
        return;
    }

    float ymid = y0 + dy / 2.0f;
    float r = r_eff;

    // Seg 0: vertical drop to the top of the first fillet.
    out.add_line(x0, y0, x0, ymid - r);

    // Arc 1: vertical -> horizontal fillet.
    // Center sits one radius horizontally toward the target and one radius up
    // from the mid-height line. Start angle / sweep chosen so the tangent leaves
    // downward and arrives horizontal toward the target.
    {
        float cx = x0 + dir * r;
        float cy = ymid - r;
        float a0 = (dir > 0.0f) ? PI : 0.0f;
        float sweep = -dir * kHalfPi;
        out.add_arc(cx, cy, r, a0, sweep);
    }

    // Seg 2: horizontal run at mid-height.
    out.add_line(x0 + dir * r, ymid, x1 - dir * r, ymid);

    // Arc 2: horizontal -> vertical fillet into the target.
    {
        float cx = x1 - dir * r;
        float cy = ymid + r;
        float a0 = -kHalfPi;
        float sweep = dir * kHalfPi;
        out.add_arc(cx, cy, r, a0, sweep);
    }

    // Seg 4: vertical drop into the target.
    out.add_line(x1, ymid + r, x1, y1);
}

void route_polyline_filleted(FilamentPath& out, const PathPoint* pts, int n, float fillet_r) {
    if (!pts || n < 2)
        return;
    if (n == 2) {
        out.add_line(pts[0].x, pts[0].y, pts[1].x, pts[1].y);
        return;
    }

    // Walking cursor: the current "pen" position. Starts at pts[0] and advances
    // to each fillet's start-trim point, then jumps to its end-trim point.
    PathPoint cursor = pts[0];

    for (int i = 1; i < n - 1; ++i) {
        const PathPoint V = pts[i];
        const PathPoint A = pts[i - 1]; // previous waypoint
        const PathPoint B = pts[i + 1]; // next waypoint

        // Incoming leg direction (A->V) and outgoing (V->B), as unit vectors.
        float in_dx = V.x - A.x, in_dy = V.y - A.y;
        float out_dx = B.x - V.x, out_dy = B.y - V.y;
        float in_len = std::sqrt(in_dx * in_dx + in_dy * in_dy);
        float out_len = std::sqrt(out_dx * out_dx + out_dy * out_dy);

        // Degenerate / duplicate waypoint (a zero-length leg). The vertex carries
        // no turn of its own, but the cursor must still advance THROUGH it so a
        // later real turn doesn't cut the corner back to the running cursor. Emit
        // the straight run cursor->V and move on.
        if (in_len < 1e-4f || out_len < 1e-4f) {
            out.add_line(cursor.x, cursor.y, V.x, V.y);
            cursor = V;
            continue;
        }

        float d1x = in_dx / in_len, d1y = in_dy / in_len;
        float d2x = out_dx / out_len, d2y = out_dy / out_len;

        // Turn measure. cross > 0 => clockwise on screen (+y down) => +sweep.
        float cross = d1x * d2y - d1y * d2x;
        float dot = d1x * d2x + d1y * d2y;

        // Collinear (no turn): no fillet, just continue the line.
        if (std::fabs(cross) < 1e-6f) {
            // Straight-through or 180 reversal — emit nothing here; the line to
            // the next trim point (or final point) covers it.
            continue;
        }

        // Interior half-angle alpha = half the angle between -d1 and d2.
        // angle(-d1, d2): cos = (-d1).d2 = -dot ; the turn angle theta between
        // legs has cos(theta) = dot, and alpha = (pi - theta)/2.
        float theta = std::atan2(std::fabs(cross), dot); // [0, pi]
        float alpha = (PI - theta) / 2.0f;               // (0, pi/2)

        float tan_a = std::tan(alpha);
        float sin_a = std::sin(alpha);
        if (tan_a < 1e-4f || sin_a < 1e-4f) {
            // Near-180 reversal with no resolvable bisector: treat as a sharp
            // corner. Advance the cursor through V so the corner isn't cut.
            out.add_line(cursor.x, cursor.y, V.x, V.y);
            cursor = V;
            continue;
        }

        // Trim length back along each leg for the desired radius.
        // Clamp r so the trim never exceeds half of either adjoining segment.
        // The incoming segment's available length is from the running cursor
        // (its real start may already be a previous fillet's end-trim point) to
        // V; the outgoing's is V to B.
        float avail_in =
            std::sqrt((V.x - cursor.x) * (V.x - cursor.x) + (V.y - cursor.y) * (V.y - cursor.y));
        float avail_out = out_len;
        float max_trim = std::min(avail_in, avail_out) * 0.5f;

        float r_eff = fillet_r;
        float t = r_eff / tan_a;
        if (t > max_trim) {
            t = max_trim;
            r_eff = t * tan_a;
        }

        // Below the meaningful-arc floor: leave a sharp corner. This is still a
        // real turn, so advance the cursor THROUGH V (emit cursor->V) — a plain
        // `continue` here would let the next emitted line run from the stale
        // cursor straight to the following trim point, cutting this corner off.
        if (r_eff < kMinFillet) {
            out.add_line(cursor.x, cursor.y, V.x, V.y);
            cursor = V;
            continue;
        }

        // Trim points on each leg.
        PathPoint t1{V.x - d1x * t, V.y - d1y * t}; // arc start (end of incoming line)
        PathPoint t2{V.x + d2x * t, V.y + d2y * t}; // arc end   (start of outgoing line)

        // Arc center: from V along the inward bisector at distance r/sin(alpha).
        // Inward bisector unit dir = normalize(d2 - d1) flipped to the inside of
        // the turn. Equivalently, center = t1 + r * (left/right normal of d1)
        // pointing toward the turn interior. Use the normal of d1 rotated toward
        // d2 (sign = sign(cross)).
        float sgn = (cross > 0.0f) ? 1.0f : -1.0f;
        // Normal of d1 rotated by +90 (screen, +y down): (-d1y, d1x). For a
        // clockwise turn (cross>0) the center is on that side; flip by sgn.
        float n1x = -d1y * sgn;
        float n1y = d1x * sgn;
        PathPoint center{t1.x + r_eff * n1x, t1.y + r_eff * n1y};

        // Emit the straight run from the running cursor to t1.
        out.add_line(cursor.x, cursor.y, t1.x, t1.y);

        // Arc start angle = angle of the radius vector center->t1. The signed
        // sweep magnitude is theta (= pi - 2*alpha, the central angle between the
        // two trim points), sign from the turn direction. Because t1/t2 are
        // symmetric about the bisector with exactly that central angle, the
        // parametrization start_angle + sign*t lands on t2 at t == theta.
        float a0 = std::atan2(t1.y - center.y, t1.x - center.x);
        float sweep = sgn * theta;

        out.add_arc(center.x, center.y, r_eff, a0, sweep);

        cursor = t2;
    }

    // Final straight run from the cursor into the last waypoint.
    out.add_line(cursor.x, cursor.y, pts[n - 1].x, pts[n - 1].y);
}

float merge_bus_slope(const MergeLaneIn* lanes, int n) {
    if (!lanes || n < 2)
        return 0.0f;
    const MergeLaneIn& first = lanes[0];
    const MergeLaneIn& last = lanes[std::min(n, FilamentPath::kMaxSegs) - 1];
    const float dx = last.slot_x - first.slot_x;
    return std::fabs(dx) < 1.0f ? 0.0f : (last.start_y - first.start_y) / dx;
}

float merge_bus_leg(float fillet_r) {
    return fillet_r + kFilletSlack;
}

namespace {
// How far below the line at slope @p k through the first lane's start the bus runs: every
// lane's drop at least @p drop.
float bus_offset(const MergeLaneIn* lanes, int n, float k, float drop) {
    float below = -INFINITY;
    for (int i = 0; i < n; ++i)
        below = std::max(below, lanes[i].start_y -
                                    (lanes[0].start_y + k * (lanes[i].slot_x - lanes[0].slot_x)));
    return below + drop;
}

float bus_drop(float fillet_r, float min_drop) {
    return std::max(kBusDropLegs * merge_bus_leg(fillet_r), min_drop);
}

// The bus's y at @p x, @p offset below the line at slope @p k through the first lane's start.
float bus_line_y(const MergeLaneIn* lanes, float k, float x, float offset) {
    return lanes[0].start_y + offset + k * (x - lanes[0].slot_x);
}
} // namespace

float merge_bus_y_at(const MergeLaneIn* lanes, int n, float x, float fillet_r, float min_drop,
                     std::optional<float> slope) {
    if (!lanes || n <= 0)
        return 0.0f;
    const int count = std::min(n, FilamentPath::kMaxSegs);
    const float k = slope.value_or(merge_bus_slope(lanes, count));
    return bus_line_y(lanes, k, x, bus_offset(lanes, count, k, bus_drop(fillet_r, min_drop)));
}

float merge_bus_hub_top(const MergeLaneIn* lanes, int n, float hub_cx, float fillet_r,
                        float min_drop, std::optional<float> slope) {
    if (!lanes || n <= 0)
        return 0.0f;
    return merge_bus_y_at(lanes, n, hub_cx, fillet_r, min_drop, slope) + merge_bus_leg(fillet_r);
}

void build_merge_bus(const MergeLaneIn* lanes, int n, float hub_cx, float hub_top, float fillet_r,
                     MergeLaneOut* out, float min_drop, std::optional<float> slope) {
    if (!lanes || !out || n <= 0)
        return;
    const int count = std::min(n, FilamentPath::kMaxSegs);
    const float k = slope.value_or(merge_bus_slope(lanes, count));
    const float leg = merge_bus_leg(fillet_r);
    // A hub standing higher than the bus wants pulls the whole bus up, shortening every drop
    // (down to none), so the route never climbs back: the drop into the hub keeps its leg while
    // the drops have room to give, and past that the bus ends at the hub's top.
    const float want = bus_offset(lanes, count, k, bus_drop(fillet_r, min_drop));
    const float least = bus_offset(lanes, count, k, 0.0f);
    const float fits = hub_top - leg - bus_line_y(lanes, k, hub_cx, 0.0f);
    const float offset = std::clamp(fits, least, want);
    const float hub_bus_y = bus_line_y(lanes, k, hub_cx, offset);
    for (int i = 0; i < count; ++i) {
        const float sx = lanes[i].slot_x;
        out[i].pts[0] = {sx, lanes[i].start_y};
        out[i].pts[1] = {sx, bus_line_y(lanes, k, sx, offset)};
        out[i].pts[2] = {hub_cx, hub_bus_y};
        out[i].pts[3] = {hub_cx, std::max(hub_top, hub_bus_y)};
    }
}

void build_merge_junction(const MergeLaneIn* lanes, int n, const HubFace& hub, MergeLaneOut* out) {
    if (!lanes || !out || n <= 0)
        return;
    const int count = std::min(n, FilamentPath::kMaxSegs);
    // The bus runs through the hub's center at its face's slope, no higher than every lane's own
    // start.
    const float k = hub.slope;
    const float offset =
        std::max(hub.cy - bus_line_y(lanes, k, hub.cx, 0.0f), bus_offset(lanes, count, k, 0.0f));
    const PathPoint center{hub.cx, bus_line_y(lanes, k, hub.cx, offset)};
    for (int i = 0; i < count; ++i) {
        const float sx = lanes[i].slot_x;
        const PathPoint start{sx, lanes[i].start_y};
        MergeLaneOut& o = out[i];
        o.pts[0] = start;
        o.pts[3] = center;
        if (std::fabs(sx - hub.cx) < hub.half_w) {
            // Over the hub: straight down into its top edge.
            const float top = std::max(start.y, hub.edge_y(sx, -1) + (center.y - hub.cy));
            o.pts[1] = {sx, (start.y + top) / 2.0f};
            o.pts[2] = {sx, top};
            continue;
        }
        const float face_x = sx < hub.cx ? hub.cx - hub.half_w : hub.cx + hub.half_w;
        o.pts[1] = {sx, bus_line_y(lanes, k, sx, offset)};
        o.pts[2] = {face_x, bus_line_y(lanes, k, face_x, offset)};
    }
}

std::vector<DashPiece> dash_polyline(const PathPoint* pts, int n, float dash_len, float gap_len) {
    std::vector<DashPiece> out;
    if (!pts || n < 2 || dash_len <= 0.0f)
        return out;
    const bool solid = gap_len <= 0.0f;

    int dash = 0;
    bool on = true;
    float left = dash_len; // length remaining in the current dash or gap
    for (int i = 0; i + 1 < n; ++i) {
        const float dx = pts[i + 1].x - pts[i].x;
        const float dy = pts[i + 1].y - pts[i].y;
        const float seg_len = std::sqrt(dx * dx + dy * dy);
        if (seg_len <= 1e-6f)
            continue;
        float at = 0.0f; // distance along this segment
        while (at < seg_len) {
            const float step = std::min(left, seg_len - at);
            if (on) {
                const float t0 = at / seg_len;
                const float t1 = (at + step) / seg_len;
                out.push_back({{pts[i].x + dx * t0, pts[i].y + dy * t0},
                               {pts[i].x + dx * t1, pts[i].y + dy * t1},
                               dash});
            }
            at += step;
            left -= step;
            if (left <= 1e-6f) {
                if (on && !solid) {
                    on = false;
                    left = gap_len;
                    ++dash;
                } else if (!on) {
                    on = true;
                    left = dash_len;
                } else {
                    left = dash_len; // solid: the dash simply continues
                }
            }
        }
    }
    return out;
}

Chevron chevron_at(PathPoint at, PathPoint dir, float half_width, float depth) {
    // Screen coords, +y down: rotating dir by -90 degrees gives (dir.y, -dir.x),
    // the counter-clockwise ("left") side.
    const PathPoint side{dir.y, -dir.x};
    const float lead = depth * 0.5f;
    const PathPoint back{at.x - dir.x * lead, at.y - dir.y * lead};
    return {{back.x + side.x * half_width, back.y + side.y * half_width},
            {at.x + dir.x * lead, at.y + dir.y * lead},
            {back.x - side.x * half_width, back.y - side.y * half_width}};
}

bool chevron_overlaps(const Chevron& c, const PathBox& box, float pad) {
    const float x1 = std::min({c.left.x, c.tip.x, c.right.x}) - pad;
    const float x2 = std::max({c.left.x, c.tip.x, c.right.x}) + pad;
    const float y1 = std::min({c.left.y, c.tip.y, c.right.y}) - pad;
    const float y2 = std::max({c.left.y, c.tip.y, c.right.y}) + pad;
    return x1 <= box.x2 && x2 >= box.x1 && y1 <= box.y2 && y2 >= box.y1;
}

ChevronSize chevron_size_for_gauge(float gauge) {
    const float g = gauge > 1.0f ? gauge : 1.0f;
    ChevronSize s;
    s.half_width = g * 0.75f;
    s.depth = g * 0.75f;
    s.stroke = std::max(g >= 4.0f ? 2.0f : 1.0f, std::round(g * 0.35f));
    s.spacing = std::max(s.half_width * 2.0f * 3.0f, s.depth * 3.0f);
    return s;
}

int centered_gauge(int gauge) {
    return gauge | 1;
}

ChevronSize pixel_centered(ChevronSize size) {
    size.half_width = std::round(size.half_width);
    size.stroke = static_cast<float>(static_cast<int>(size.stroke) | 1);
    return size;
}

namespace {

// Index of the segment holding arc length @p d (clamped to the path).
int seg_index_at(const FilamentPath& p, float d) {
    float accum = 0.0f;
    for (int i = 0; i < p.count; ++i) {
        accum += seg_length(p.segs[i]);
        if (d <= accum)
            return i;
    }
    return p.count - 1;
}

} // namespace

int chevrons_along(const FilamentPath& p, const ChevronSize& size, float phase, bool reverse,
                   Chevron* out, int max, const bool* seg_shown) {
    if (!out || max <= 0 || p.count <= 0 || size.spacing <= 0.0f)
        return 0;
    const float total = path_length(p);
    const float lead = size.depth * 0.5f;
    if (total < size.depth)
        return 0;

    float start = std::fmod(phase, size.spacing);
    if (start < 0.0f)
        start += size.spacing;

    int n = 0;
    for (float d = start; d <= total && n < max; d += size.spacing) {
        if (d < lead || d > total - lead)
            continue;
        const float pos = reverse ? (total - d) : d;
        // The round caps reach a stroke past the arm ends.
        const float reach = lead + size.stroke;
        if (seg_shown &&
            (!seg_shown[seg_index_at(p, pos - reach)] || !seg_shown[seg_index_at(p, pos + reach)]))
            continue;
        PathPoint tangent;
        const PathPoint at = path_point_at(p, pos, &tangent);
        const PathPoint dir = reverse ? PathPoint{-tangent.x, -tangent.y} : tangent;
        out[n++] = chevron_at(at, dir, size.half_width, size.depth);
    }
    return n;
}

} // namespace pathgeo
} // namespace ui
} // namespace helix
