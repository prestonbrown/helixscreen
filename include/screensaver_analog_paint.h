// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "screensaver_frame.h"
#include "screensaver_pixel_writer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

/**
 * @file screensaver_analog_paint.h
 * @brief Antialiased shapes for the analog clock and the eyes, each drawn from its distance field
 *
 * Every shape is a signed distance (negative inside, in pixels) evaluated per pixel over its
 * bounding box. One coverage rule draws all of them: with `grow` px added to the shape and the
 * edge spread over `soft` px, a crisp shape is (0, 1), a glow is (r, 2r) at low alpha, and a
 * drop shadow is the shape offset and softened. Angles are degrees clockwise from 12 o'clock.
 * No LVGL.
 */

namespace helix::ui {

/// A point in frame pixels.
struct APt {
    float x = 0.0f;
    float y = 0.0f;
};

/// The point `r` px from (cx, cy) at `deg` clockwise from 12 o'clock.
inline APt polar(float cx, float cy, float r, float deg) {
    const float t = deg * 0.017453292f;
    return {cx + r * std::sin(t), cy - r * std::cos(t)};
}

/// How a shape's edge is drawn: `alpha` (0 to 1) at full coverage, the shape grown by `grow` px,
/// its edge spread over `soft` px (1 is a one-pixel antialiased edge).
struct AEdge {
    float alpha = 1.0f;
    float grow = 0.0f;
    float soft = 1.0f;
};

/// Coverage (0 to 1) of a pixel at signed distance `d` from a shape drawn with `e`.
inline float edge_cover(float d, const AEdge& e) {
    const float v = 0.5f - (d - e.grow) / e.soft;
    return v <= 0.0f ? 0.0f : (v >= 1.0f ? 1.0f : v);
}

/**
 * @brief Signed distance, in px, from (x, y) to an ellipse centred on the origin
 *
 * Semi-axes `rx` and `ry` (> 0). The first-order estimate k0 (k0 - 1) / k1: exact on the axes
 * and close enough near the outline for a one-pixel antialiased edge, which is all a shape's
 * coverage reads.
 */
inline float ellipse_distance(float x, float y, float rx, float ry) {
    const float ux = x / rx;
    const float uy = y / ry;
    const float k0 = std::sqrt(ux * ux + uy * uy);
    const float vx = ux / rx;
    const float vy = uy / ry;
    const float k1 = std::sqrt(vx * vx + vy * vy);
    if (k1 < 1e-6f) {
        return -std::min(rx, ry);
    }
    return k0 * (k0 - 1.0f) / k1;
}

/// The pixel box of a shape spanning (x1, y1)-(x2, y2) drawn with `pad` px of edge, glow or
/// shadow around it.
DirtyRect apaint_box(float x1, float y1, float x2, float y2, float pad);

/// The runs of APainter::field_in_runs() that visit every pixel of a row.
struct AWholeRow {
    template <typename Visit>
    void operator()(int32_t, int32_t x1, int32_t x2, Visit&& visit) const {
        visit(x1, x2);
    }
};

/**
 * @brief Draws shapes into a frame, clipped to one box
 *
 * Pixels are blended over what is there and dithered on RGB565, so a 16 bpp frame shows smooth
 * gradients and edges without bands.
 */
class APainter {
  public:
    APainter(const FrameTarget& frame, const DirtyRect& clip);

    /// A filled disc.
    void disc(APt c, float r, Rgb color, const AEdge& e = {});
    /// A filled ellipse with semi-axes `rx` and `ry`.
    void ellipse(APt c, float rx, float ry, Rgb color, const AEdge& e = {});
    /// A ring between radii `r_in` and `r_out`.
    void ring(APt c, float r_in, float r_out, Rgb color, const AEdge& e = {});
    /// The part of a ring from `deg0` clockwise to `deg1` (a span of 360 or more is the whole
    /// ring), with square ends.
    void arc(APt c, float r_in, float r_out, float deg0, float deg1, Rgb color,
             const AEdge& e = {});
    /// A pie slice of radius `r` from `deg0` clockwise to `deg1`.
    void wedge(APt c, float r, float deg0, float deg1, Rgb color, const AEdge& e = {});
    /// A stroke `w` px wide from `a` to `b`, with round ends when `round` and square ends at
    /// the points otherwise.
    void segment(APt a, APt b, float w, Rgb color, bool round, const AEdge& e = {});
    /// A tapered bar from `a` (`w0` wide) to `b` (`w1` wide), square ended: a hand or a baton.
    void taper(APt a, APt b, float w0, float w1, Rgb color, const AEdge& e = {});
    /// A disc whose colour runs from `inner` at the focus (`fx`, `fy` in units of `r` from the
    /// centre) to `outer` at the rim.
    void radial_disc(APt c, float r, Rgb inner, Rgb outer, float fx, float fy);
    /// A ring shaded like brushed steel: `light` facing the top left, `dark` facing the bottom
    /// right.
    void steel_ring(APt c, float r_in, float r_out, Rgb light, Rgb dark);
    /// A sweep's afterglow: a ring band from `deg_head - span` to `deg_head` whose alpha falls
    /// from `alpha` at the head to 0 at the tail, squared.
    void trail(APt c, float r_in, float r_out, float deg_head, float span, Rgb color, float alpha);
    /// A rectangle with corners rounded by `radius`.
    void round_rect(float x1, float y1, float x2, float y2, float radius, Rgb color,
                    const AEdge& e = {});
    /// Blends `color` over every pixel of the clip at `alpha`.
    void fill(Rgb color, float alpha = 1.0f);
    /// Blends a `w` x `h` coverage map with its top left at (x, y) in `color`.
    void coverage(const uint8_t* cov, int32_t w, int32_t h, int32_t x, int32_t y, Rgb color,
                  float alpha = 1.0f);

    /**
     * @brief Any shape given by its signed distance, inside the box (x1, y1)-(x2, y2)
     *
     * `dist(px, py)` is the distance in px from the pixel centre (px, py), negative inside:
     * an intersection (the larger of two distances), a union (the smaller), or a field cached
     * per pixel. The box bounds the shape; nothing outside it is visited.
     */
    template <typename Dist>
    void field(float x1, float y1, float x2, float y2, Rgb color, Dist&& dist,
               const AEdge& e = {}) {
        field_in_runs(x1, y1, x2, y2, color, dist, AWholeRow{}, e);
    }

    /**
     * @brief field() visiting only the runs of each row that `runs` names
     *
     * `runs(y, x1, x2, visit)` calls `visit(a, b)` for each run of columns a to b inside
     * [x1, x2] of row `y` that may be covered: a caller that knows where its shape cannot reach
     * (a cached field's rows, the hollow of a ring) skips those pixels without asking `dist`.
     */
    template <typename Dist, typename Runs>
    void field_in_runs(float x1, float y1, float x2, float y2, Rgb color, Dist&& dist, Runs&& runs,
                       const AEdge& e = {}) {
        const float pad = e.grow + e.soft;
        shade(
            x1 - pad, y1 - pad, x2 + pad, y2 + pad, color, e.alpha,
            [&](float px, float py) { return edge_cover(dist(px, py), e); }, runs);
    }

    const DirtyRect& clip() const {
        return clip_;
    }

  private:
    /// Visits every clipped pixel of the box (x1, y1)-(x2, y2), blending `color` by the
    /// coverage `cov(px, py)` returns for the pixel centre.
    template <typename Cov, typename Runs = AWholeRow>
    void shade(float x1, float y1, float x2, float y2, Rgb color, float alpha, Cov&& cov,
               Runs&& runs = AWholeRow{}) {
        if (clip_.empty() || alpha <= 0.0f) {
            return;
        }
        DirtyRect box = apaint_box(x1, y1, x2, y2, 1.0f);
        box = {std::max(box.x1, clip_.x1), std::max(box.y1, clip_.y1), std::min(box.x2, clip_.x2),
               std::min(box.y2, clip_.y2)};
        if (box.empty()) {
            return;
        }
        for (int32_t y = box.y1; y <= box.y2; y++) {
            const float py = static_cast<float>(y) + 0.5f;
            runs(y, box.x1, box.x2, [&](int32_t from, int32_t to) {
                for (int32_t x = std::max(from, box.x1); x <= std::min(to, box.x2); x++) {
                    const float c = cov(static_cast<float>(x) + 0.5f, py);
                    if (c <= 0.0f) {
                        continue;
                    }
                    const float a = c * alpha;
                    if (a >= 0.999f) {
                        writer_.put_dithered(x, y, color);
                    } else {
                        writer_.blend_over(x, y, color, a);
                    }
                }
            });
        }
    }

    FrameTarget frame_;
    DirtyRect clip_;
    PixelWriter writer_;
};

/// apaint_box() of the segment from `a` to `b`, `pad` px round it.
DirtyRect apaint_segment_box(APt a, APt b, float pad);

} // namespace helix::ui
