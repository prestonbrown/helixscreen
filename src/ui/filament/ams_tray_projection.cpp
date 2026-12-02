// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_tray_projection.h"

#include <algorithm>
#include <cmath>

namespace helix::ui::tray {

namespace {
constexpr float PI = 3.14159265358979f;
constexpr int kHullSamples = 181;
// The band is a 7 px stroke blurred with a 5 px Gaussian.
constexpr float kSheenBand = 7.0f;
constexpr float kSheenSigma = 5.0f;
constexpr int kSheenReach = 12; // rows either side of the centre
constexpr int kSheenMinOpa = 2;

float gauss_cdf(float x) {
    return 0.5f * (1.0f + std::erf(x / std::sqrt(2.0f)));
}
} // namespace

float box_depth(float spool_size) {
    return 2.0f * kSpoolFlangeRadius * spool_size * (1.0f + kBoxDepthMargin);
}

float box_rise(float depth) {
    return std::round(kDepthRise * depth);
}

float end_cap_width(const UnitShell* shell, float spool_size) {
    const float clearance = shell ? shell->cap_clearance_px * spool_size / kShellReferenceSpool
                                  : kDepthSkew * kSpoolFlangeRadius * spool_size;
    return spool_size * kSpoolWidth / 2.0f + clearance;
}

PointF cheek_point(const TrayBox& b, const UnitShell& shell, float spool_size, float x, int i) {
    const ProfilePoint& p = shell.cheek[i];
    return proj(b, x, b.ft - p.height_px * spool_size / kShellReferenceSpool,
                p.depth_frac * b.depth);
}

PointF cheek_under(const TrayBox& b, const UnitShell& shell, float spool_size, float x,
                   PointF upper) {
    const float z = std::clamp((upper.x - x) / kDepthSkew, 0.0f, b.depth);
    const float frac = b.depth > 0 ? z / b.depth : 0.0f;
    float height = shell.cheek[shell.cheek_n - 1].height_px;
    for (int i = 0; i + 1 < shell.cheek_n; ++i) {
        const ProfilePoint& p0 = shell.cheek[i];
        const ProfilePoint& p1 = shell.cheek[i + 1];
        if (frac <= p1.depth_frac) {
            const float t = (frac - p0.depth_frac) / (p1.depth_frac - p0.depth_frac);
            height = p0.height_px + (p1.height_px - p0.height_px) * t;
            break;
        }
    }
    return proj(b, x, b.ft - height * spool_size / kShellReferenceSpool, z);
}

void front_part_box(const TrayBox& b, const FrontPart& part, float spool_size, float lane_x,
                    float out[4]) {
    const float scale = spool_size / kShellReferenceSpool;
    float x0 = 0, x1 = 0;
    switch (part.anchor) {
    case FrontAnchor::Span:
        x0 = b.fl + part.x0 * scale;
        x1 = b.fr - part.x1 * scale;
        break;
    case FrontAnchor::Lane:
        x0 = lane_x + part.x0 * scale;
        x1 = lane_x + part.x1 * scale;
        break;
    case FrontAnchor::Center:
        x0 = (b.fl + b.fr) / 2.0f + part.x0 * scale;
        x1 = (b.fl + b.fr) / 2.0f + part.x1 * scale;
        break;
    case FrontAnchor::Left:
        x0 = b.fl + part.x0 * scale;
        x1 = b.fl + part.x1 * scale;
        break;
    case FrontAnchor::Right:
        x0 = b.fr - part.x1 * scale;
        x1 = b.fr - part.x0 * scale;
        break;
    }
    // A narrow row must not push a part past the unit's ends.
    out[0] = std::clamp(x0, b.fl, b.fr);
    out[1] = b.ft + part.y0 * scale;
    out[2] = std::clamp(x1, b.fl, b.fr);
    out[3] = b.ft + part.y1 * scale;
}

ProfilePoint shell_cap_sample(const UnitShell& shell, int i, int n) {
    const float at = n > 1 ? (float)i * (float)(shell.dome_n - 1) / (float)(n - 1) : 0.0f;
    const int lo = std::min((int)at, shell.dome_n - 2);
    const float t = at - (float)lo;
    const ProfilePoint& p0 = shell.dome[lo];
    const ProfilePoint& p1 = shell.dome[lo + 1];
    return {p0.depth_frac + (p1.depth_frac - p0.depth_frac) * t,
            p0.height_px + (p1.height_px - p0.height_px) * t};
}

void shell_cap_polyline(const TrayBox& b, const UnitShell& shell, float spool_size, float x,
                        PointF* out, int n) {
    const float scale = spool_size / kShellReferenceSpool;
    for (int i = 0; i < n; ++i) {
        const ProfilePoint p = shell_cap_sample(shell, i, n);
        out[i] = proj(b, x, b.ft - p.height_px * scale, p.depth_frac * b.depth);
    }
}

bool shell_lid_top_run(const UnitShell& shell, int n, int& first, int& last) {
    first = last = -1;
    if (shell.dome_n < 2 || n < 1)
        return false;
    float crest = 0.0f;
    for (int i = 0; i < n; ++i)
        crest = std::max(crest, shell_cap_sample(shell, i, n).height_px);
    for (int i = 0; i < n; ++i) {
        if (shell_cap_sample(shell, i, n).height_px >= crest - 0.5f) {
            first = first < 0 ? i : first;
            last = i;
        }
    }
    return first >= 0;
}

float spool_pitch(float spool_size) {
    return std::round(spool_size * kSpoolWidth * kPackedPitch);
}

float unit_width(int lanes, float spool_size) {
    return (float)std::max(lanes - 1, 0) * spool_pitch(spool_size) +
           2 * end_cap_width(nullptr, spool_size) + kDepthSkew * box_depth(spool_size);
}

int32_t fit_spool_size(float width, int lanes, int32_t max_size) {
    int32_t size = max_size;
    while (size > 1 && unit_width(lanes, (float)size) > width)
        --size;
    return size;
}

PointF proj(const TrayBox& b, float x, float y, float z) {
    return {x + kDepthSkew * z, y - b.rise * z / b.depth};
}

TrayFaces tray_faces(const TrayBox& b) {
    const PointF fl_t{b.fl, b.ft}, fr_t{b.fr, b.ft}, fl_b{b.fl, b.fb}, fr_b{b.fr, b.fb};
    const PointF bl_t = proj(b, b.fl, b.ft - b.back_extra, b.depth);
    const PointF br_t = proj(b, b.fr, b.ft - b.back_extra, b.depth);
    const PointF bl_b = proj(b, b.fl, b.fb, b.depth);
    const PointF br_b = proj(b, b.fr, b.fb, b.depth);
    return {{bl_t, br_t, br_b, bl_b},
            {fl_b, fr_b, br_b, bl_b},
            {fl_t, bl_t, bl_b, fl_b},
            {fl_t, fr_t, fr_b, fl_b},
            {fr_t, br_t, br_b, fr_b}};
}

std::array<Edge, 7> near_edges(const TrayFaces& f) {
    const PointF fl_t = f.front[0], fr_t = f.front[1], fr_b = f.front[2], fl_b = f.front[3];
    const PointF br_t = f.back_wall[1], br_b = f.back_wall[2];
    return {{{fl_t, fr_t},
             {fl_b, fr_b},
             {fl_t, fl_b},
             {fr_t, fr_b},
             {fr_t, br_t},
             {fr_b, br_b},
             {br_t, br_b}}};
}

std::array<Edge, 2> far_edges(const TrayFaces& f) {
    return {{{f.front[0], f.back_wall[0]}, {f.front[3], f.back_wall[3]}}};
}

float spool_front_cy(const TrayBox& b, float flange_ry) {
    return b.fb - flange_ry - kSpoolFloorGap;
}

PointF spool_center(const TrayBox& b, float slot_x, float flange_ry) {
    return proj(b, slot_x, spool_front_cy(b, flange_ry), b.depth / 2.0f);
}

float lid_height(const TrayBox& b, float flange_ry) {
    return b.ft - b.back_extra / 2.0f - spool_front_cy(b, flange_ry) + flange_ry + kLidGap;
}

PointF cap_point(const TrayBox& b, float lid_h, float x_end, float theta) {
    const float z = b.depth / 2.0f * (1.0f + std::cos(theta));
    const float h = b.back_extra * z / b.depth + lid_h * std::sin(theta);
    return proj(b, x_end, b.ft - h, z);
}

int cap_polyline(const TrayBox& b, float lid_h, float x_end, PointF* out, int n) {
    for (int i = 0; i < n; ++i) {
        const float theta = PI * (1.0f - (float)i / (float)(n - 1));
        out[i] = cap_point(b, lid_h, x_end, theta);
    }
    return n;
}

float unit_top_y(const TrayBox& b, float lid_h, bool has_lid) {
    if (!has_lid)
        return b.ft - b.back_extra - b.rise;
    // Both caps share the profile, so the hull's top is the profile's top.
    float top = b.ft;
    for (int i = 0; i < kHullSamples; ++i) {
        const float theta = PI * (float)i / (float)(kHullSamples - 1);
        top = std::min(top, cap_point(b, lid_h, b.fl, theta).y);
    }
    return top;
}

PointF lane_badge_origin(const TrayBox& b, float lane_x, float lane_half, float badge_w,
                         float badge_h, float inset) {
    const float x = std::max(lane_x - badge_w / 2.0f, lane_x + lane_half - badge_w - inset);
    const float y = std::max(b.ft, b.fb - badge_h - 2 * inset);
    return {x, y};
}

BadgeBesideMark badge_beside_mark(float mark_right, float mark_mid_y, float badge_w, float badge_h,
                                  float gap, float right_limit, float max_scale, float min_w) {
    BadgeBesideMark out;
    const float left = mark_right + gap;
    const float room = right_limit - gap - left;
    out.scale = badge_w > 0 ? std::clamp(room / badge_w, 0.0f, max_scale) : max_scale;
    const float drawn_w = out.scale * badge_w;
    out.fits = drawn_w > 0 && drawn_w + 0.01f >= min_w;
    // The transform scales about the badge's middle: its drawn left edge stays at left.
    out.origin = {left - badge_w * (1.0f - out.scale) / 2.0f, mark_mid_y - badge_h / 2.0f};
    return out;
}

float pill_left_x(const TrayBox& b) {
    return proj(b, b.fr, b.ft, b.depth).x;
}

float pill_left_x(const TrayBox& b, float clear_of) {
    return std::max(pill_left_x(b), clear_of);
}

int leader_dots(const PointF* pts, int n, float step, PointF* out, int max) {
    if (n <= 0 || step <= 0 || max <= 0)
        return 0;
    int count = 0;
    out[count++] = {std::round(pts[0].x), std::round(pts[0].y)};
    float carried = 0; // distance walked since the last dot
    for (int i = 0; i + 1 < n && count < max; ++i) {
        const float dx = pts[i + 1].x - pts[i].x, dy = pts[i + 1].y - pts[i].y;
        const float len = std::sqrt(dx * dx + dy * dy);
        float at = step - carried;
        while (at <= len && count < max) {
            out[count++] = {std::round(pts[i].x + dx * at / len),
                            std::round(pts[i].y + dy * at / len)};
            at += step;
        }
        carried = len - (at - step);
    }
    return count;
}

LidMode lid_mode(const AmsUnit& unit, bool has_physical_tray, bool dryer_supported) {
    if (!has_physical_tray)
        return LidMode::None;
    if (unit.environment.has_value() || unit.reports_climate || dryer_supported)
        return LidMode::Unit;
    for (const auto& slot : unit.slots) {
        if (slot.environment.has_value())
            return LidMode::PerLane;
    }
    return LidMode::None;
}

LidMode lid_mode(const UnitShell& shell) {
    if (shell.dome_n == 0)
        return LidMode::None;
    return shell.lid_spans_row ? LidMode::Unit : LidMode::PerLane;
}

float spool_floor_gap(const UnitShell* shell, float shell_scale) {
    return kSpoolFloorGap + (shell ? shell->spool_lift_px * shell_scale : 0.0f);
}

float lane_lid_half_width(float slot_spacing, const TrayBox& b) {
    return slot_spacing / 2.0f - kDepthSkew * b.depth / 4.0f - 1.0f;
}

int sheen_rows(const TrayBox& b, float lid_h, float alpha, SheenSpan& span, SheenRow* rows) {
    const float theta = kSheenThetaDeg * PI / 180.0f;
    const PointF left = cap_point(b, lid_h, b.fl, theta);
    const PointF right = cap_point(b, lid_h, b.fr, theta);
    const float width = right.x - left.x;
    const float fade_in = std::min(70.0f, width * 0.3f);
    const float fade_out = std::min(110.0f, width * 0.4f);
    span.x0 = left.x + std::min(20.0f, width * 0.1f);
    span.x1 = right.x - std::min(30.0f, width * 0.1f);
    span.full0 = span.x0 + fade_in;
    span.full1 = span.x1 - fade_out;
    // The ramps are 0.3 and 0.4 of the lid's width inside a 0.8 span, so they
    // never cross: every band that fades in also reaches full strength.
    if (span.x1 <= span.x0)
        return 0;

    int n = 0;
    for (int k = -kSheenReach; k <= kSheenReach; ++k) {
        const float d = (float)k;
        const float cover = gauss_cdf((d + kSheenBand / 2) / kSheenSigma) -
                            gauss_cdf((d - kSheenBand / 2) / kSheenSigma);
        const long opa = std::lround(alpha * 255.0f * cover);
        if (opa < kSheenMinOpa)
            continue;
        rows[n++] = {left.y + d, (uint8_t)std::min<long>(opa, 255)};
    }
    return n;
}

} // namespace helix::ui::tray
