// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_eyes_internal.h"
#include "screensaver_pixel_writer.h"

namespace helix::ui {

using screensaver::random_below;
using screensaver::random_between;
using screensaver::random_int;
using screensaver::smoothstep01;
using screensaver::unit_random;

namespace eyes_detail {

/// Distance from (x, y) to the segment from -(ax, ay) to (ax, ay).
float segment_distance(float x, float y, float ax, float ay) {
    const float l2 = ax * ax + ay * ay;
    const float t = std::clamp((x * ax + y * ay) / l2, -1.0f, 1.0f);
    return len2(x - t * ax, y - t * ay);
}

/// A closed, smiling eye: a stroke `t` wide along an arc from (+-ax, ye) up to (0, apex).
float arc_glyph_distance(float x, float y, float rx, float ry) {
    const float t = 0.36f * ry;
    const float ax = 0.92f * rx - 0.5f * t;
    const float ye = 0.4f * ry;
    const float apex = -0.45f * ry;
    const float h = ye - apex;
    const float rad = (ax * ax + h * h) / (2.0f * h);
    const float cy = apex + rad;
    const float l = len2(x, y - cy);
    float d = 0.0f;
    if (l > 1e-4f && cy + rad * (y - cy) / l <= ye) {
        d = std::fabs(l - rad);
    } else {
        d = std::min(len2(x - ax, y - ye), len2(x + ax, y - ye));
    }
    return d - 0.5f * t;
}

/// An X: two strokes crossing at the center, reaching `a` along each axis.
float cross_glyph_distance(float x, float y, float rx, float ry) {
    const float m = std::min(rx, ry);
    const float a = 0.72f * m;
    const float t = 0.34f * m;
    return std::min(segment_distance(x, y, a, a), segment_distance(x, y, a, -a)) - 0.5f * t;
}

/// A heart about `rad` px from its middle to its edge, point down.
float heart_distance(float x, float y, float rad) {
    // The lobes reach 0.674 of the unit heart from its middle at (0, 0.55).
    const float sc = rad / 0.68f;
    const float px = std::fabs(x) / sc;
    const float py = 0.55f - y / sc;
    float d = 0.0f;
    if (px + py > 1.0f) {
        d = len2(px - 0.25f, py - 0.75f) - 0.35355339f;
    } else {
        const float m = 0.5f * std::max(px + py, 0.0f);
        const float a = (px * px) + (py - 1.0f) * (py - 1.0f);
        const float b = (px - m) * (px - m) + (py - m) * (py - m);
        d = std::sqrt(std::min(a, b)) * (px - py > 0.0f ? 1.0f : -1.0f);
    }
    return d * sc;
}

/// A spiral stroke inside a disc of `rad` px, turned by `turn` radians.
float spiral_distance(float x, float y, float rad, float turn) {
    const float gap = rad / 2.3f;
    const float rho = len2(x, y);
    float phi = std::atan2(y, x) - turn;
    phi -= std::floor(phi / 6.28318530718f) * 6.28318530718f;
    const float u = rho / gap - phi / 6.28318530718f;
    const float frac = u - std::floor(u);
    const float line = std::min(frac, 1.0f - frac) * gap - 0.17f * gap;
    return std::max(line, rho - rad);
}

/// Radius of what the gaze carries: the iris or pupil, or a glossy eye's highlight spread.
float gaze_spread_px(const EyesStyle& s, float r) {
    return s.glossy ? 0.55f * s.rx * r : std::max(s.iris_r, s.pupil_r) * r;
}

/// Reach, in px, of the gaze-carried drawing around the pupil center.
float gaze_reach_px(const EyesStyle& s, float r) {
    const float spread = gaze_spread_px(s, r);
    return s.glossy ? 0.45f * spread + s.highlight_r * r : spread;
}

/// The lid lines of one eye in its own coordinates: x from the center, positive toward the
/// nose when multiplied by `inner`. A blink brings both lids to a crease at `meet`: the upper

LidGeom lid_geom(const EyesStyle& s, float r, const EyesPose& pose, float blink, float inner) {
    const float rx = s.rx * r;
    const float ry = s.ry * r;
    const float ow = eyes_outline_px(r);
    LidGeom g{};
    g.b = blink;
    g.inner = inner;
    g.yl0 = (ry + ow) * (1.0f - pose.lower);
    g.c_l = pose.lower * 0.35f * ry / (rx * rx);
    g.meet = 0.4f * ry;
    g.a_u = lerpf(-ry - ow, g.yl0, pose.upper);
    g.s_u = pose.slant * ry / rx;
    return g;
}

DirtyRect box_round(float cx, float cy, float rx, float ry) {
    return {static_cast<int32_t>(std::floor(cx - rx)), static_cast<int32_t>(std::floor(cy - ry)),
            static_cast<int32_t>(std::ceil(cx + rx)), static_cast<int32_t>(std::ceil(cy + ry))};
}

DirtyRect intersect(const DirtyRect& a, const DirtyRect& b) {
    const DirtyRect c{std::max(a.x1, b.x1), std::max(a.y1, b.y1), std::min(a.x2, b.x2),
                      std::min(a.y2, b.y2)};
    return c.empty() ? DirtyRect{} : c;
}

} // namespace eyes_detail

float eyes_outline_px(float r) {
    return std::max(2.0f, 0.055f * r);
}

float eyes_scale(const EyesStyle& style, int32_t w, int32_t h) {
    const float width_units = style.sep + 2.0f * (style.rx + kOutlineRoom);
    const float height_units =
        2.0f * style.ry + room_above(style) + room_below(style) + kOutlineRoom;
    return std::max(1.0f, std::min(static_cast<float>(w) * kEyesWidthShare / width_units,
                                   static_cast<float>(h) * kEyesHeightShare / height_units));
}

float eye_shape_distance(const EyesStyle& style, float r, float x, float y) {
    const float rx = style.rx * r;
    const float ry = style.ry * r;
    switch (style.shape) {
    case EyeShape::PILL: {
        const float qx = std::max(std::fabs(x) - std::max(rx - ry, 0.0f), 0.0f);
        return len2(qx, y) - ry;
    }
    case EyeShape::ALMOND: {
        // Two circles through both points (+-rx, 0), one reaching up to -ry, one down to ry.
        const float k = (rx * rx - ry * ry) / (2.0f * ry);
        const float rad = k + ry;
        return std::max(len2(x, y - k) - rad, len2(x, y + k) - rad);
    }
    case EyeShape::CUP:
        // A deep oval reaching down to ry, cut flat at -ry.
        return std::max(ellipse_distance(x, y + 0.6f * ry, rx, 1.6f * ry), -ry - y);
    case EyeShape::ARC:
        return arc_glyph_distance(x, y, rx, ry);
    case EyeShape::CROSS:
        return cross_glyph_distance(x, y, rx, ry);
    case EyeShape::ELLIPSE:
    default:
        return ellipse_distance(x, y, rx, ry);
    }
}

float eyes_pupil_distance(const EyesStyle& style, float r, float x, float y, uint64_t t_ms) {
    const float rad = style.pupil_r * r;
    switch (style.pupil_kind) {
    case EyesPupil::HEART:
        return heart_distance(x, y, rad);
    case EyesPupil::SPIRAL: {
        const float turn =
            6.28318530718f * static_cast<float>(t_ms % kSpiralTurnMs) / kSpiralTurnMs;
        return spiral_distance(x, y, rad, turn);
    }
    case EyesPupil::DISC:
    default:
        return len2(x, y) - rad;
    }
}

size_t eyes_next_style(std::minstd_rand& rng, size_t current, EyesMood mood) {
    // The `k`th style (from 0) that `ok` accepts, and how many it accepts.
    auto nth = [current](auto ok, int k) {
        for (size_t i = 0; i < kEyesStyleCount; i++) {
            if (i != current && ok(kEyesStyles[i]) && k-- == 0) {
                return i;
            }
        }
        return kEyesStyleCount;
    };
    auto count = [current](auto ok) {
        int n = 0;
        for (size_t i = 0; i < kEyesStyleCount; i++) {
            n += (i != current && ok(kEyesStyles[i])) ? 1 : 0;
        }
        return n;
    };
    auto pick = [&](auto ok) {
        const int n = count(ok);
        return n > 0 ? nth(ok, random_below(rng, n)) : kEyesStyleCount;
    };
    if (mood != EyesMood::CALM && random_below(rng, 100) < kEyesMoodBiasPct) {
        const size_t i = pick([mood](const EyesStyle& st) { return st.mood == mood; });
        if (i < kEyesStyleCount) {
            return i;
        }
    }
    size_t i = pick([](const EyesStyle&) { return true; });
    if (kEyesStyles[i].rare && random_below(rng, kEyesRareKeepOneIn) != 0) {
        i = pick([](const EyesStyle& st) { return !st.rare; });
    }
    return i;
}

float eyes_pupil_keep_px(const EyesStyle& style, float r) {
    const float core =
        style.glossy ? gaze_reach_px(style, r) : std::max(style.pupil_r, 0.7f * style.iris_r) * r;
    return core + eyes_outline_px(r) * 0.5f + 1.0f;
}

APt eyes_pupil_offset(const EyesStyle& style, float r, float gx, float gy) {
    const float m = len2(gx, gy);
    if (m < 1e-6f) {
        return {};
    }
    const float dx = gx / m;
    const float dy = gy / m;
    const float keep = eyes_pupil_keep_px(style, r);
    if (eye_shape_distance(style, r, 0.0f, 0.0f) > -keep) {
        return {};
    }
    float lo = 0.0f;
    float hi = std::max(style.rx, style.ry) * r;
    for (int i = 0; i < 16; i++) {
        const float mid = 0.5f * (lo + hi);
        if (eye_shape_distance(style, r, dx * mid, dy * mid) <= -keep) {
            lo = mid;
        } else {
            hi = mid;
        }
    }
    const float t = lo * std::min(m, 1.0f);
    return {dx * t, dy * t};
}

DirtyRect eyes_clock_box(int32_t w, int32_t h, EyesCorner corner) {
    const auto margin = static_cast<int32_t>(
        std::lround(kEyesClockMarginShare * static_cast<float>(std::min(w, h))));
    const auto bw = static_cast<int32_t>(std::lround(kEyesClockWidthShare * static_cast<float>(w)));
    const auto bh =
        static_cast<int32_t>(std::lround(kEyesClockHeightShare * static_cast<float>(h)));
    const bool bottom = corner == EyesCorner::BOTTOM_LEFT || corner == EyesCorner::BOTTOM_RIGHT;
    const int32_t x1 = eyes_corner_right(corner) ? w - margin - bw : margin;
    const int32_t y1 = bottom ? h - margin - bh : margin;
    return {x1, y1, x1 + bw - 1, y1 + bh - 1};
}

} // namespace helix::ui
