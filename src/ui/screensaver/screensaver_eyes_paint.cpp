// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_eyes_internal.h"
#include "screensaver_pixel_writer.h"

namespace helix::ui {

namespace {

/// Widths, in units of the scale, of a lash's and a brow's stroke, and a tear's radius.
constexpr float kLashW = 0.075f;
constexpr float kBrowW = 0.1f;
constexpr float kTearR = 0.12f;
/// Px a repainted box reaches past what it covers, for antialiased edges and rounding.
constexpr float kEdgePad = 2.0f;

/// The points a brow's stroke runs through, outer end first: a quadratic curve bowed up.
using BrowPoints = std::array<APt, 5>;
BrowPoints brow_points(const EyesStyle& s, float r, APt c, const EyesPose& pose, float inner) {
    const float rx = s.rx * r;
    const float base = c.y - s.ry * r - 0.3f * r - pose.brow_raise * 0.16f * r;
    const float half = 0.72f * rx;
    const APt outer{c.x - inner * half, base - pose.brow_tilt * 0.14f * r};
    const APt in{c.x + inner * half, base + pose.brow_tilt * 0.14f * r};
    const APt ctl{c.x, base - 0.14f * r};
    BrowPoints pts{};
    for (size_t k = 0; k < pts.size(); k++) {
        const float t = static_cast<float>(k) / static_cast<float>(pts.size() - 1);
        const float a = (1.0f - t) * (1.0f - t);
        const float b = 2.0f * (1.0f - t) * t;
        const float cc = t * t;
        pts[k] = {a * outer.x + b * ctl.x + cc * in.x, a * outer.y + b * ctl.y + cc * in.y};
    }
    pts.front() = outer;
    return pts;
}

/// Where a tear `tear` (0 to 1) of the way down the cheek is centered.
APt tear_center(const EyesStyle& s, float r, APt c, float tear, float inner) {
    const float rx = s.rx * r;
    const float ry = s.ry * r;
    return {c.x - inner * 0.45f * rx, c.y + 0.7f * ry + tear * (0.3f * ry + 0.5f * r)};
}

/// Grows `box` to cover a round-capped stroke `w` px wide through `pts`.
template <size_t N> void add_stroke(DirtyRect& box, const std::array<APt, N>& pts, float w) {
    for (const APt& pt : pts) {
        box.add(box_round(pt.x, pt.y, 0.5f * w + kEdgePad, 0.5f * w + kEdgePad));
    }
}

} // namespace

using screensaver::random_below;
using screensaver::random_between;
using screensaver::random_int;
using screensaver::smoothstep01;
using screensaver::unit_random;

float EyesSim::field_at(APt c, float px, float py) const {
    // Painting visits only pixels of the frame, whose centres are positive, so truncation
    // finds the pixel without a floor call.
    const int32_t i = static_cast<int32_t>(px) - (static_cast<int32_t>(c.x) - fw_);
    const int32_t j = static_cast<int32_t>(py) - (static_cast<int32_t>(c.y) - fh_);
    if (i < 0 || j < 0 || i >= 2 * fw_ || j >= 2 * fh_) {
        return 16.0f;
    }
    return static_cast<float>(field_[static_cast<size_t>(j) * static_cast<size_t>(2 * fw_) +
                                     static_cast<size_t>(i)]) /
           kFieldUnit;
}

std::pair<APt, APt> EyesSim::lash_at(const LidGeom& lid, APt c, int i) const {
    const EyesStyle& s = kEyesStyles[style_];
    const float r = r_;
    const float ow = eyes_outline_px(r);
    const float x = static_cast<float>(i - 1) * 0.5f * (s.rx * r);
    const float root_y =
        std::max(lid.upper_y(x), lash_top_[static_cast<size_t>(i)]) - ow * 0.5f - 0.06f * r;
    const float lean = static_cast<float>(i - 1) * 0.45f;
    const float n = len2(lean, 1.0f);
    const APt root{c.x + x, c.y + root_y};
    const APt tip{root.x + lean / n * 0.24f * r, root.y - 0.24f * r / n};
    return {root, tip};
}

void EyesSim::add_look_dirty(const Drawn& was, const Drawn& now, size_t eye,
                             std::vector<DirtyRect>& dirty) const {
    const EyesStyle& s = kEyesStyles[style_];
    const EyeLook& a = was.eyes[eye];
    const EyeLook& b = now.eyes[eye];
    const float r = r_;
    const APt c = center_of(now, eye);
    const float inner = eye == 0 ? 1.0f : -1.0f;
    const DirtyRect field_box{static_cast<int32_t>(c.x) - fw_, static_cast<int32_t>(c.y) - fh_,
                              static_cast<int32_t>(c.x) + fw_ - 1,
                              static_cast<int32_t>(c.y) + fh_ - 1};

    if (a.pupil.x != b.pupil.x || a.pupil.y != b.pupil.y || now.pupil_ms != was.pupil_ms) {
        DirtyRect box = was.iris_box[eye];
        box.add(now.iris_box[eye]);
        dirty.push_back(box);
    }
    if (a.tear != b.tear) {
        const float rd = kTearR * r + kEdgePad;
        DirtyRect box;
        for (const EyeLook* look : {&a, &b}) {
            if (look->tear > 0.0f) {
                const APt t = tear_center(s, r, c, look->tear, inner);
                box.add(box_round(t.x, t.y - 0.5f * rd, rd, 1.5f * rd));
            }
        }
        dirty.push_back(box);
    }
    // A glyph is its outline alone: its lids, lashes and brows are never drawn.
    if (eye_shape_is_glyph(s.shape) || (a.pose == b.pose && a.blink == b.blink)) {
        return;
    }

    if (s.brows &&
        (a.pose.brow_raise != b.pose.brow_raise || a.pose.brow_tilt != b.pose.brow_tilt)) {
        DirtyRect box;
        add_stroke(box, brow_points(s, r, c, a.pose, inner), kBrowW * r);
        add_stroke(box, brow_points(s, r, c, b.pose, inner), kBrowW * r);
        dirty.push_back(box);
    }

    // Each lid repaints the rows between its old line and its new one, widened by the line's
    // ink, across the shape: above both lines the lid covers the same pixels, below both the
    // eye shows through the same.
    const LidGeom la = lid_geom(s, r, a.pose, a.blink, inner);
    const LidGeom lb = lid_geom(s, r, b.pose, b.blink, inner);
    const float reach = eyes_outline_px(r) * 0.75f + kEdgePad + 1.0f;
    float u_lo = std::numeric_limits<float>::max();
    float u_hi = std::numeric_limits<float>::lowest();
    float l_lo = u_lo;
    float l_hi = u_hi;
    bool upper_moved = false;
    bool lower_moved = false;
    // Half-pixel steps across the shape find each line's extremes to well inside the reach.
    for (int32_t i = -2 * fw_; i <= 2 * fw_; i++) {
        const float x = 0.5f * static_cast<float>(i);
        const float ua = la.upper_y(x);
        const float ub = lb.upper_y(x);
        const float da = la.lower_y(x);
        const float db = lb.lower_y(x);
        upper_moved = upper_moved || ua != ub;
        lower_moved = lower_moved || da != db;
        u_lo = std::min({u_lo, ua, ub});
        u_hi = std::max({u_hi, ua, ub});
        l_lo = std::min({l_lo, da, db});
        l_hi = std::max({l_hi, da, db});
    }
    const auto rows = [&](float lo, float hi) {
        return intersect({field_box.x1, static_cast<int32_t>(std::floor(c.y + lo - reach)),
                          field_box.x2, static_cast<int32_t>(std::ceil(c.y + hi + reach))},
                         field_box);
    };
    DirtyRect upper = upper_moved ? rows(u_lo, u_hi) : DirtyRect{};
    if (s.lashes && upper_moved) {
        // The lashes ride the upper lid where it drops below the shape's top.
        for (int i = 0; i < 3; i++) {
            const auto [ra, ta] = lash_at(la, c, i);
            const auto [rb, tb] = lash_at(lb, c, i);
            if (ra.y != rb.y) {
                add_stroke(upper, std::array<APt, 4>{ra, ta, rb, tb}, kLashW * r);
            }
        }
    }
    dirty.push_back(upper);
    if (lower_moved) {
        dirty.push_back(rows(l_lo, l_hi));
    }
}

void EyesSim::paint(FrameTarget& frame, const DirtyRect& clip, const Drawn& d) const {
    if (clip.empty()) {
        return;
    }
    PixelWriter(frame).fill_rect(clip, kBackground);
    APainter p(frame, clip);
    for (size_t e = 0; e < 2; e++) {
        if (clip.intersects(d.eye_box[e])) {
            paint_eye(p, d, e);
        }
    }
}

void EyesSim::paint_eye(APainter& p, const Drawn& d, size_t eye) const {
    const EyesStyle& s = kEyesStyles[style_];
    const float r = r_;
    const APt c = center_of(d, eye);
    const EyeLook& look = d.eyes[eye];
    const float ow = eyes_outline_px(r);
    const auto f = [&](float x, float y) { return field_at(c, x, y); };
    // Anything clipped to the shape: outside it (f at least 0.5) nothing shows, so `dist` is
    // not worked out there.
    const auto clipped = [&](float x, float y, auto&& dist) {
        const float fv = f(x, y);
        return fv >= 0.5f ? fv : std::max(dist(), fv);
    };
    const float sx1 = c.x - static_cast<float>(fw_);
    const float sx2 = c.x + static_cast<float>(fw_) - 1.0f;
    const float sy1 = c.y - static_cast<float>(fh_);
    const float sy2 = c.y + static_cast<float>(fh_) - 1.0f;

    // The runs of a row the shape (in_shape) or its outline (on_rim) can cover, from the
    // field's rows.
    const int32_t col0 = static_cast<int32_t>(c.x) - fw_;
    const int32_t row0 = static_cast<int32_t>(c.y) - fh_;
    const auto row_at = [&](int32_t y) -> const FieldRow* {
        const int32_t j = y - row0;
        return j < 0 || j >= 2 * fh_ ? nullptr : &field_rows_[static_cast<size_t>(j)];
    };
    const auto in_shape = [&](int32_t y, int32_t x1, int32_t x2, auto&& visit) {
        if (const FieldRow* fr = row_at(y)) {
            visit(std::max(x1, col0 + fr->out_lo), std::min(x2, col0 + fr->out_hi));
        }
    };
    const auto on_rim = [&](int32_t y, int32_t x1, int32_t x2, auto&& visit) {
        const FieldRow* fr = row_at(y);
        if (fr == nullptr) {
            return;
        }
        const int32_t a = std::max(x1, col0 + fr->out_lo);
        const int32_t b = std::min(x2, col0 + fr->out_hi);
        if (fr->in_lo > fr->in_hi) {
            visit(a, b);
            return;
        }
        visit(a, std::min(b, col0 + fr->in_lo - 1));
        visit(std::max(a, col0 + fr->in_hi + 1), b);
    };

    p.field_in_runs(sx1, sy1, sx2, sy2, s.glossy ? kGlossBody : kSclera, f, in_shape);
    if (eye_shape_is_glyph(s.shape)) {
        // A glyph is its shape alone, outlined.
        p.field_in_runs(
            sx1, sy1, sx2, sy2, kInk,
            [&](float x, float y) { return std::fabs(f(x, y)) - ow * 0.5f; }, on_rim);
        return;
    }

    // Iris, pupil and highlights, clipped to the shape.
    const APt pc = look.pupil;
    // The runs of a row inside the shape that a ring about `at` from `r_in` to `r_out` px (a
    // disc when r_in is 0) can cover: its antialiased edges and a px of rounding included.
    const auto in_ring = [&](APt at, float r_in, float r_out) {
        return [&, at, r_in, r_out](int32_t y, int32_t x1, int32_t x2, auto&& visit) {
            const float dy = (static_cast<float>(y) + 0.5f) - at.y;
            const float ro = r_out + 1.5f;
            if (dy * dy >= ro * ro) {
                return;
            }
            const float wo = std::sqrt(ro * ro - dy * dy);
            const int32_t lo = std::max(x1, static_cast<int32_t>(std::floor(at.x - wo - 0.5f)));
            const int32_t hi = std::min(x2, static_cast<int32_t>(std::ceil(at.x + wo - 0.5f)));
            const float ri = r_in - 1.5f;
            if (ri <= 0.0f || dy * dy >= ri * ri) {
                in_shape(y, lo, hi, visit);
                return;
            }
            const float wi = std::sqrt(ri * ri - dy * dy);
            in_shape(y, lo, static_cast<int32_t>(std::ceil(at.x - wi - 0.5f)), visit);
            in_shape(y, static_cast<int32_t>(std::floor(at.x + wi - 0.5f)), hi, visit);
        };
    };
    const auto disc_in_eye = [&](APt at, float rad, Rgb color) {
        p.field_in_runs(
            at.x - rad, at.y - rad, at.x + rad, at.y + rad, color,
            [&](float x, float y) {
                return clipped(x, y, [&] { return len2(x - at.x, y - at.y) - rad; });
            },
            in_ring(at, 0.0f, rad));
    };
    if (s.iris_r > 0.0f) {
        const float ir = s.iris_r * r;
        const float rim = std::max(1.5f, 0.12f * ir);
        disc_in_eye(pc, ir, s.iris);
        p.field_in_runs(
            pc.x - ir, pc.y - ir, pc.x + ir, pc.y + ir, scale_rgb_by(s.iris, 0.62f),
            [&](float x, float y) {
                return clipped(x, y, [&] {
                    const float dist = len2(x - pc.x, y - pc.y);
                    return std::fabs(dist - (ir - rim * 0.5f)) - rim * 0.5f;
                });
            },
            in_ring(pc, ir - rim, ir));
    }
    if (s.pupil_r > 0.0f) {
        const float pr = s.pupil_r * r;
        const auto pupil = [&](float x, float y) {
            return eyes_pupil_distance(s, r, x - pc.x, y - pc.y, d.pupil_ms);
        };
        const auto pupil_field = [&](Rgb color, auto&& dist) {
            p.field_in_runs(pc.x - pr, pc.y - pr, pc.x + pr, pc.y + pr, color, dist, in_shape);
        };
        switch (s.pupil_kind) {
        case EyesPupil::HEART: {
            // A red heart with an ink rim.
            const float rim = std::max(1.2f, 0.07f * pr);
            pupil_field(kHeart, [&](float x, float y) {
                return clipped(x, y, [&] { return pupil(x, y); });
            });
            pupil_field(kInk, [&](float x, float y) {
                return clipped(x, y, [&] { return std::fabs(pupil(x, y)) - rim * 0.5f; });
            });
            break;
        }
        case EyesPupil::SPIRAL:
            pupil_field(
                kInk, [&](float x, float y) { return clipped(x, y, [&] { return pupil(x, y); }); });
            break;
        case EyesPupil::DISC:
        default:
            disc_in_eye(pc, pr, kInk);
            break;
        }
    }
    const float spread = gaze_spread_px(s, r);
    const float hl = s.highlight_r * r;
    if (hl > 0.0f) {
        disc_in_eye({pc.x + 0.30f * spread, pc.y - 0.34f * spread}, hl, kHighlight);
        disc_in_eye({pc.x - 0.28f * spread, pc.y + 0.30f * spread}, 0.45f * hl, kHighlight);
        if (s.teary) {
            // A wet eye catches a third light.
            disc_in_eye({pc.x - 0.36f * spread, pc.y - 0.2f * spread}, 0.3f * hl, kHighlight);
        }
    }

    // Lids: the upper comes down over the eye and the lower rises, each edged with a line.
    const float inner = eye == 0 ? 1.0f : -1.0f;
    const LidGeom lid = lid_geom(s, r, look.pose, look.blink, inner);
    const Rgb lid_color = s.glossy ? kGlossLid : kLid;
    const float lw = ow * 0.75f;
    // Each lid line's height and slope normalizer, once per column of the shape: what
    // upper_d() and lower_d() would work out again at every pixel of the column.
    lid_cols_.resize(static_cast<size_t>(2 * fw_));
    float u_lo = std::numeric_limits<float>::max();
    float u_hi = std::numeric_limits<float>::lowest();
    float l_lo = u_lo;
    float l_hi = u_hi;
    float norm_hi = 1.0f;
    for (int32_t i = 0; i < 2 * fw_; i++) {
        const float x = (static_cast<float>(col0 + i) + 0.5f) - c.x;
        LidColumn& k = lid_cols_[static_cast<size_t>(i)];
        float slope = 0.0f;
        k.upper = lid.upper_y(x, &slope);
        k.upper_norm = std::sqrt(1.0f + slope * slope);
        k.lower = lid.lower_y(x, &slope);
        k.lower_norm = std::sqrt(1.0f + slope * slope);
        u_lo = std::min(u_lo, k.upper);
        u_hi = std::max(u_hi, k.upper);
        l_lo = std::min(l_lo, k.lower);
        l_hi = std::max(l_hi, k.lower);
        norm_hi = std::max({norm_hi, k.upper_norm, k.lower_norm});
    }
    const auto column = [&](float x) -> const LidColumn& {
        const auto i = static_cast<size_t>(static_cast<int32_t>(x) - col0);
        return lid_cols_[std::min(i, lid_cols_.size() - 1)];
    };
    const auto lid_in = [&](float x, float y, auto&& d) {
        return clipped(x, y, [&] { return d(column(x), y - c.y); });
    };
    const auto du = [](const LidColumn& k, float dy) { return (dy - k.upper) / k.upper_norm; };
    const auto dl = [](const LidColumn& k, float dy) { return (k.lower - dy) / k.lower_norm; };
    // Rows a line's ink can reach either side of it: half its width and the antialiased edge,
    // stretched by the steepest slope, then a px of rounding.
    const float ink = (lw * 0.5f + 0.5f) * norm_hi + 1.0f;
    if (c.y + u_hi + lw > sy1) {
        p.field_in_runs(
            sx1, sy1, sx2, c.y + u_hi + 1.0f, lid_color,
            [&](float x, float y) { return lid_in(x, y, du); }, in_shape);
        p.field_in_runs(
            sx1, c.y + u_lo - ink, sx2, c.y + u_hi + ink, kInk,
            [&](float x, float y) {
                return lid_in(x, y, [&](const LidColumn& k, float dy) {
                    return std::fabs(du(k, dy)) - lw * 0.5f;
                });
            },
            in_shape);
    }
    if (c.y + l_lo - lw < sy2) {
        p.field_in_runs(
            sx1, c.y + l_lo - 1.0f, sx2, sy2, lid_color,
            [&](float x, float y) { return lid_in(x, y, dl); }, in_shape);
        p.field_in_runs(
            sx1, c.y + l_lo - ink, sx2, c.y + l_hi + ink, kInk,
            [&](float x, float y) {
                return lid_in(x, y, [&](const LidColumn& k, float dy) {
                    return std::fabs(dl(k, dy)) - lw * 0.5f;
                });
            },
            in_shape);
    }

    // The outline over everything inside it.
    const float rim_w = s.glossy ? ow * 0.8f : ow;
    p.field_in_runs(
        sx1, sy1, sx2, sy2, s.glossy ? kSclera : kInk,
        [&](float x, float y) { return std::fabs(f(x, y)) - rim_w * 0.5f; }, on_rim);

    if (look.tear > 0.0f) {
        // A drop from the lower lid's outer end down the cheek, its top drawn out to a point.
        const float rd = kTearR * r;
        const APt t = tear_center(s, r, c, look.tear, inner);
        p.field(t.x - rd, t.y - rd / 0.5f, t.x + rd, t.y + rd, kTear, [&](float x, float y) {
            const float dy = y - t.y;
            return len2(x - t.x, dy < 0.0f ? dy * 0.5f : dy) - rd;
        });
        p.disc({t.x - 0.35f * rd, t.y - 0.1f * rd}, 0.28f * rd, kHighlight);
    }

    if (s.lashes) {
        for (int i = 0; i < 3; i++) {
            const auto [root, tip] = lash_at(lid, c, i);
            p.segment(root, tip, kLashW * r, kHair, true);
        }
    }

    if (s.brows) {
        const BrowPoints pts = brow_points(s, r, c, look.pose, inner);
        for (size_t k = 1; k < pts.size(); k++) {
            p.segment(pts[k - 1], pts[k], kBrowW * r, kHair, true);
        }
    }
}

} // namespace helix::ui
