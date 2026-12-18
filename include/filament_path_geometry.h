// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cmath>
#include <cstdint>
#include <optional>
#include <vector>

/**
 * @file filament_path_geometry.h
 * @brief Pure-geometry foundation for AMS filament-path rendering.
 *
 * Orthogonal lane routing: straight vertical runs joined by true quarter-circle
 * arc fillets. This module is intentionally LVGL-free (plain floats) so it can
 * be unit-tested headlessly; the canvas renderer (filament_tube_stroker)
 * consumes the resulting ARC segments by walking their exact float
 * parametrization as a fan of short straight chords (lv_draw_line), so arc and
 * line bands stay flush at every joint.
 *
 * Coordinate system: SCREEN coordinates, +y is DOWN.
 *   - Angle 0 = +x axis.
 *   - Positive angles rotate toward +y (standard atan2 in screen space).
 *   - Positive sweep = CLOCKWISE on screen.
 */

namespace helix {
namespace ui {
namespace pathgeo {

struct PathPoint {
    float x = 0.0f;
    float y = 0.0f;
};

struct PathSeg {
    enum Type { LINE, ARC };
    Type type = LINE;

    // LINE: p0 -> p1
    PathPoint p0;
    PathPoint p1;

    // ARC: circle center, centerline radius, start angle, signed sweep (radians).
    // A point on the arc at parameter t in [0, |sweep|] is:
    //   angle = start_angle + sign(sweep) * t
    //   (cx + r*cos(angle), cy + r*sin(angle))
    PathPoint center;
    float radius = 0.0f;
    float start_angle = 0.0f;
    float sweep = 0.0f;
};

struct FilamentPath {
    static constexpr int kMaxSegs = 16;

    PathSeg segs[kMaxSegs];
    int count = 0;

    /// Append a straight segment. Zero-length lines are skipped.
    void add_line(float x0, float y0, float x1, float y1);

    /// Append an arc segment (center, centerline radius, start angle, signed sweep).
    void add_arc(float cx, float cy, float r, float a0, float sweep);

    void clear();
};

/// Move every segment of @p p by (@p dx, @p dy).
void translate_path(FilamentPath& p, float dx, float dy);

/// LINE: euclidean distance. ARC: |sweep| * radius.
float seg_length(const PathSeg& s);

/// Sum of all segment lengths.
float path_length(const FilamentPath& p);

/**
 * @brief Point at arc-length distance @p d along the whole path.
 *
 * @p d is clamped to [0, total_length]. If @p tangent_out is non-null it
 * receives the unit tangent direction (pointing in the direction of increasing
 * arc length) at that point.
 */
PathPoint path_point_at(const FilamentPath& p, float d, PathPoint* tangent_out = nullptr);

/// Split @p p at arc-length @p d (clamped to the path): @p head gets the part
/// before it, @p tail the rest, each continuing where the other stops. A
/// segment the cut falls inside becomes one piece on either side.
void split_path(const FilamentPath& p, float d, FilamentPath& head, FilamentPath& tail);

/// Arc-length distance along @p p of the path point nearest @p q (0 for an empty path). If
/// @p dist_out is non-null it receives the distance from @p q to that point.
float path_project(const FilamentPath& p, PathPoint q, float* dist_out = nullptr);

/**
 * @brief Orthogonal lane routing from (x0,y0) DOWN to (x1,y1), y1 > y0.
 *
 * Produces: vertical drop -> quarter-arc fillet -> horizontal run at mid-height
 * -> quarter-arc fillet -> vertical drop into (x1,y1). Segments are appended to
 * @p out (it is NOT cleared first).
 *
 * @p fillet_r is the desired centerline fillet radius; the effective radius is
 * clamped to r_eff = min(fillet_r, |dx|/2, dy/2).
 *
 * Degenerate cases:
 *   - y1 <= y0     -> single straight LINE p0->p1 (defensive fallback)
 *   - |dx| < 2.0   -> single vertical LINE
 *   - r_eff < 2.0  -> 45-degree jog: vertical, diagonal LINE, vertical (no arcs)
 */
void route_orthogonal(FilamentPath& out, float x0, float y0, float x1, float y1, float fillet_r);

/**
 * @brief General filleted-polyline routing through arbitrary waypoints.
 *
 * Appends LINE segments through @p pts (n points) with a tangent circular-arc
 * fillet inserted at each interior vertex. Unlike route_orthogonal this does NOT
 * assume perpendicular bends — corners between non-orthogonal segments are
 * filleted with standard corner-fillet math. Segments are appended to @p out (it
 * is NOT cleared first).
 *
 * At interior vertex V with incoming unit direction d1 and outgoing unit
 * direction d2:
 *   - interior half-angle alpha = half the angle between -d1 and d2,
 *   - tangent trim back along each leg t = r_eff / tan(alpha),
 *   - arc center sits r_eff / sin(alpha) from V along the inward bisector,
 *   - sweep magnitude = pi - 2*alpha, sign from cross(d1, d2) in screen coords
 *     (+y down): positive cross => clockwise on screen => positive sweep
 *     (matching the ARC convention so path_point_at walks it forward).
 *
 * Per-vertex r_eff is clamped so the trim never exceeds half of either adjoining
 * segment length. Collinear vertices (cross ~ 0) get no fillet (the line simply
 * continues); duplicate / degenerate-short legs fall back to plain lines.
 *
 * Degenerate cases:
 *   - n < 2          -> nothing appended
 *   - n == 2         -> single straight LINE pts[0]->pts[1]
 *
 * @p fillet_r is the desired centerline fillet radius (clamped per vertex).
 */
void route_polyline_filleted(FilamentPath& out, const PathPoint* pts, int n, float fillet_r);

/**
 * @brief Input descriptor for one lane feeding a hub merge.
 *
 * @p slot_x is the lane's source column (the x it drops from). @p start_y is the
 * y its drop to the bus begins at (its outlet, below the lane's sensor).
 */
struct MergeLaneIn {
    float slot_x = 0.0f;
    float start_y = 0.0f;
};

/// Output waypoints for one merge lane: the 4-point polyline
/// (slot_x,start_y) -> (slot_x,bus_y) -> (hub_cx,hub_bus_y) -> (hub_cx,hub_top)
/// ready to feed route_polyline_filleted.
struct MergeLaneOut {
    PathPoint pts[4];
};

/// The line through the first and last lanes' starts, dy/dx: the bus's slope where the caller
/// knows no edge for the lanes to run parallel to. 0 for one lane, or for lanes stacked in one
/// column.
float merge_bus_slope(const MergeLaneIn* lanes, int n);

/// The straight room a bus corner keeps on each of its legs: the fillet and its slack.
float merge_bus_leg(float fillet_r);

/// The bus's y at @p x: a line at @p slope (merge_bus_slope() where none is given), a drop below
/// the lanes' starts. The drop is a fillet leg and a half (room for the fillet at each end of
/// it), or @p min_drop where that is more, and every lane drops at least that far: the lane whose
/// start lies lowest against the line sets how low the whole bus runs.
float merge_bus_y_at(const MergeLaneIn* lanes, int n, float x, float fillet_r,
                     float min_drop = 0.0f, std::optional<float> slope = std::nullopt);

/// The highest a hub's top stands under the bus at @p hub_cx, its lanes dropping into its top:
/// a fillet leg below the bus.
float merge_bus_hub_top(const MergeLaneIn* lanes, int n, float hub_cx, float fillet_r,
                        float min_drop = 0.0f, std::optional<float> slope = std::nullopt);

/**
 * @brief The lanes' routes into a hub over one shared bus.
 *
 * Every lane drops below its own start onto the bus, a straight line at @p slope (parallel to
 * the unit's slanted bottom edge; merge_bus_slope() where none is given) a drop below the lanes
 * (merge_bus_y_at()), runs
 * along it to the hub's center and drops into the hub's top there. The lanes' runs overlap on
 * the bus: the hub is only as wide as its own label, wherever the lanes sit.
 *
 * A route never climbs back above the bus: a @p hub_top higher than merge_bus_hub_top() pulls
 * the whole bus up, shortening every drop, so the drop into the hub keeps its fillet leg; with
 * no drop left to give, the bus runs along the lanes' own row and ends at the hub's top. A hub
 * lower than that makes the drop into the hub longer.
 *
 * @param lanes    lane sources (size @p n), ordered left to right.
 * @param hub_cx   hub center x: where every lane enters the hub.
 * @param hub_top  y of the hub box's top edge.
 * @param fillet_r fillet radius the caller routes with (sets the drop and leg room).
 * @param out      per-lane waypoints (size @p n).
 * @param min_drop the least drop below each start: room for a sensor band midway down it.
 * @param slope    the bus's slope; merge_bus_slope() where none is given.
 */
void build_merge_bus(const MergeLaneIn* lanes, int n, float hub_cx, float hub_top, float fillet_r,
                     MergeLaneOut* out, float min_drop = 0.0f,
                     std::optional<float> slope = std::nullopt);

/// A hub's face standing on its lanes' bus where the bus crosses its center: a box @p half_w
/// either side of (cx, cy) and @p half_h above and below it, its top and bottom edges at @p slope
/// (the bus's). The one place a point on the face is worked out.
struct HubFace {
    float cx = 0.0f;
    float cy = 0.0f;
    float half_w = 0.0f;
    float half_h = 0.0f;
    float slope = 0.0f;

    /// How far the face stands lower at @p x than at its center column.
    float offset(float x) const {
        return slope * (x - cx);
    }
    /// offset() in whole pixels: how far a piece drawn on the face moves at column @p x.
    int32_t drop(float x) const {
        return (int32_t)std::lround(offset(x));
    }
    /// The y of its top edge (@p side -1), center line (0) or bottom edge (+1) at @p x.
    float edge_y(float x, int side) const {
        return cy + (float)side * half_h + offset(x);
    }
    /// How far its corners reach past its center column's top and bottom, in whole pixels: 0
    /// where that comes to under half a pixel, the face then drawn level.
    int32_t reach() const {
        const float r = std::fabs(slope) * std::floor(half_w);
        return r >= 0.5f ? (int32_t)std::ceil(r) : 0;
    }
    /// The unit direction across the face's bottom edge, downward: a band lying along that edge.
    PathPoint across() const {
        const float norm = std::sqrt(1.0f + slope * slope);
        return {-slope / norm, 1.0f / norm};
    }
};

/**
 * @brief The lanes' routes onto one bus that runs through @p hub's center.
 *
 * The bus is the line at the face's slope through the hub's center. Every lane drops below its
 * own start onto it (all the same length where their starts lie on the line through the first
 * and last; one below that line lowers the whole bus) and runs along it to the hub's near side
 * face: a lane left of the hub ends at its left face, one right of it at its right face, both on
 * the bus at the face's middle. A lane over the hub drops straight into its top edge. A hub
 * standing higher than the lanes' starts allow pulls the bus up no further than their own row,
 * so no route climbs back.
 *
 * Per lane: pts[0] its start, pts[1] its corner onto the bus (for a lane over the hub, a point
 * on its drop), pts[2] where it meets the hub, pts[3] the hub's center. The visible route is
 * pts[0..2]; pts[2] -> pts[3] runs inside the hub.
 */
void build_merge_junction(const MergeLaneIn* lanes, int n, const HubFace& hub, MergeLaneOut* out);

/// One straight piece of a dash. A dash that crosses a bend of the polyline is two or more
/// pieces sharing @p dash, each ending where the next begins.
struct DashPiece {
    PathPoint a;
    PathPoint b;
    int dash = 0; ///< index of the dash this piece belongs to
};

/**
 * @brief Cut a polyline into dashes with ONE phase along its whole length.
 *
 * Starts with a dash and alternates @p dash_len on, @p gap_len off, measured along the
 * path, so the pattern flows through every bend instead of restarting on each segment. The
 * last dash is clipped where the path ends; a path shorter than one dash gives one partial
 * dash. Fewer than two points, a zero-length path or a non-positive @p dash_len give none.
 * A non-positive @p gap_len draws the path solid.
 */
std::vector<DashPiece> dash_polyline(const PathPoint* pts, int n, float dash_len, float gap_len);

/// One chevron: two arms meeting at @p tip, which points the way the filament
/// travels. Each arm runs from its end (@p left / @p right) to the tip.
struct Chevron {
    PathPoint left;
    PathPoint tip;
    PathPoint right;
};

/**
 * @brief Chevron centered on @p at, its tip pointing along the unit vector @p dir.
 *
 * The tip leads the center by half of @p depth and the arm ends trail it by
 * the other half, spread @p half_width to either side across the travel
 * direction. "Left" is the side counter-clockwise of @p dir on screen.
 */
Chevron chevron_at(PathPoint at, PathPoint dir, float half_width, float depth);

/// Axis-aligned box, inclusive, in the path's coordinates.
struct PathBox {
    float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
};

/// Whether any point of @p c, grown by @p pad, falls inside @p box.
bool chevron_overlaps(const Chevron& c, const PathBox& box, float pad);

/// Chevron dimensions for a tube or column of one width, all in pixels.
struct ChevronSize {
    float half_width = 0.0f; ///< arm spread to each side of the centerline
    float depth = 0.0f;      ///< tip-to-arm-end length along the travel direction
    float stroke = 1.0f;     ///< arm line width
    float spacing = 0.0f;    ///< center-to-center distance along the path
};

/**
 * @brief Size chevrons from the width of the tube they stream along.
 *
 * The arms spread slightly past the tube walls so the shape reads over the
 * filament at a 4-8px tube gauge, the stroke is about a third of the gauge
 * (2px from a 4px gauge up, 1px below it), and chevrons sit three spans apart. A non-positive @p
 * gauge is treated as 1px.
 */
ChevronSize chevron_size_for_gauge(float gauge);

/// The nearest odd pixel width at or above @p gauge, so a vertical tube has a
/// center pixel a chevron can share.
int centered_gauge(int gauge);

/// @p size with a whole-pixel arm spread and an odd stroke, so arms rasterize
/// evenly to each side of a vertical centerline.
ChevronSize pixel_centered(ChevronSize size);

/**
 * @brief Chevrons streaming along @p p, written to @p out (at most @p max).
 *
 * Centers sit @p size.spacing apart, the first one @p phase past the start of
 * travel. Travel runs from the path's start to its end, or from its end back
 * to its start when @p reverse is set (unload, retract); the tips point the way
 * of travel and a growing @p phase moves the whole stream that way. A chevron
 * whose tip or arm ends would pass either end of the path is left out, and so
 * is one reaching into a segment @p seg_shown marks false (a run hidden inside
 * an opaque box); a null @p seg_shown shows every segment. Returns the count
 * written; an empty path, a non-positive spacing or a null @p out gives 0.
 */
int chevrons_along(const FilamentPath& p, const ChevronSize& size, float phase, bool reverse,
                   Chevron* out, int max, const bool* seg_shown = nullptr);

} // namespace pathgeo
} // namespace ui
} // namespace helix
