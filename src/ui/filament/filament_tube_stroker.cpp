// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_tube_stroker.h"

#include "board_identity.h"
#include "memory_utils.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <cmath>

namespace helix {
namespace ui {

bool reduced_effects_for(const board::Info& board, bool constrained_memory) {
    return board.reduced_effects || constrained_memory;
}

// Installed memory does not change at runtime, so only it is cached; the board is
// asked each call so a test's board override is honoured.
bool reduced_effects() {
    static const bool constrained = helix::get_system_memory_info().is_constrained_device();
    return reduced_effects_for(board::current_info(), constrained);
}

// Color helpers delegate to ams_draw so there is one definition of the
// darken/lighten/blend math across the AMS drawing code.
lv_color_t tube_darken(lv_color_t c, uint8_t amt) {
    return ams_draw::darken_color(c, amt);
}

lv_color_t tube_lighten(lv_color_t c, uint8_t amt) {
    return ams_draw::lighten_color(c, amt);
}

lv_color_t tube_blend(lv_color_t c1, lv_color_t c2, float factor) {
    return ams_draw::blend_color(c1, c2, factor);
}

// Stroke a path with N concentric passes.
void stroke_path(lv_layer_t* layer, const pg::FilamentPath& path, const TubePass* passes,
                 int n_passes, bool open_start, bool open_end) {
    if (path.count <= 0)
        return;

    for (int pi = 0; pi < n_passes; pi++) {
        const TubePass& pass = passes[pi];
        if (pass.width <= 0)
            continue;

        // Opaque passes use round caps at EVERY joint: same-color opaque
        // overdraw is invisible, and round ends close the wedge notches that
        // butt caps leave wherever adjacent segments/chords meet at an angle
        // (~13° between chords).
        const bool round_joints = (pass.opa >= LV_OPA_COVER);

        for (int i = 0; i < path.count; i++) {
            const pg::PathSeg& s = path.segs[i];
            bool first = (i == 0);
            bool last = (i == path.count - 1);

            if (s.type == pg::PathSeg::LINE) {
                lv_draw_line_dsc_t dsc;
                lv_draw_line_dsc_init(&dsc);
                dsc.color = pass.color;
                dsc.width = pass.width;
                dsc.opa = pass.opa;
                // Float coords passed directly (LV_USE_FLOAT) — no rounding.
                dsc.p1.x = s.p0.x;
                dsc.p1.y = s.p0.y;
                dsc.p2.x = s.p1.x;
                dsc.p2.y = s.p1.y;
                dsc.round_start = first ? !open_start : round_joints;
                dsc.round_end = last ? !open_end : round_joints;
                lv_draw_line(layer, &dsc);
            } else {
                // ARC: rendered as a fan of short straight chords at FLOAT
                // precision (lv_draw_line), NOT lv_draw_arc.
                //
                // Why not lv_draw_arc: it takes an INTEGER center (lv_point_t)
                // and an INTEGER OUTER radius (uint16_t), while lines draw at
                // float precision. For odd pass widths the true outer edge is at
                // a half-pixel (centerline_r + w/2 = x.5) and rounds, shifting the
                // arc band ~0.5px radially versus the adjoining line band —
                // visible misalignment at every fillet joint. Chords inherit the
                // exact float arc parametrization, so line and arc bands stay
                // flush.
                //
                // Angle convention (unchanged from pathgeo and the geometry
                // module): angle 0 = +x, positive angle rotates toward +y (screen
                // down), positive sweep = CLOCKWISE on screen. A point at
                // parameter t in [0, |sweep|] is
                //   angle = start_angle + sign(sweep) * t
                //   (cx + r*cos angle, cy + r*sin angle).
                const float r = s.radius;
                const float sweep = s.sweep;
                const float a0 = s.start_angle;
                const float abs_sweep = std::fabs(sweep);
                const float sgn = (sweep >= 0.0f) ? 1.0f : -1.0f;

                // Subdivide so the chord sagitta error stays < ~0.1px:
                //   sagitta = r * (1 - cos(half_step)) < 0.1
                //   => half_step < acos(1 - 0.1/r), step < 2*half_step
                //   => n = ceil(|sweep| / step). Clamp n to [4, 16].
                int n_chords = 4;
                if (r > 0.0f) {
                    float arg = 1.0f - 0.1f / r;
                    if (arg < -1.0f)
                        arg = -1.0f; // tiny r: just clamp to the floor below
                    float step = 2.0f * std::acos(arg);
                    if (step > 1e-6f)
                        n_chords = (int)std::ceil(abs_sweep / step);
                }
                if (n_chords < 4)
                    n_chords = 4;
                if (n_chords > 16)
                    n_chords = 16;

                const float dt = abs_sweep / (float)n_chords;
                float prev_a = a0;
                float prev_x = s.center.x + r * std::cos(prev_a);
                float prev_y = s.center.y + r * std::sin(prev_a);

                for (int c = 0; c < n_chords; c++) {
                    float cur_a = a0 + sgn * dt * (float)(c + 1);
                    float cur_x = s.center.x + r * std::cos(cur_a);
                    float cur_y = s.center.y + r * std::sin(cur_a);

                    lv_draw_line_dsc_t dsc;
                    lv_draw_line_dsc_init(&dsc);
                    dsc.color = pass.color;
                    dsc.width = pass.width;
                    dsc.opa = pass.opa;
                    dsc.p1.x = prev_x;
                    dsc.p1.y = prev_y;
                    dsc.p2.x = cur_x;
                    dsc.p2.y = cur_y;
                    // Opaque passes: round caps at every chord joint (see
                    // round_joints above).
                    const bool path_start = first && c == 0;
                    const bool path_end = last && c == n_chords - 1;
                    dsc.round_start = path_start ? !open_start : round_joints;
                    dsc.round_end = path_end ? !open_end : round_joints;
                    lv_draw_line(layer, &dsc);

                    prev_a = cur_a;
                    prev_x = cur_x;
                    prev_y = cur_y;
                }
            }
        }
    }
}

namespace {

struct InkPiece {
    float x0, y0, x1, y1, s_mid;
};

// Walks @p path in pieces whose ends fall on multiples of the step in route distance (arcs on
// the finer @p arc_step), so a pattern keyed to the distance repeats exactly.
template <typename Fn>
void for_each_ink_piece(const pg::FilamentPath& path, float s0, float step, float arc_step,
                        Fn&& fn) {
    float s = s0;
    for (int i = 0; i < path.count; ++i) {
        const pg::PathSeg& seg = path.segs[i];
        const float len = pg::seg_length(seg);
        if (len <= 0.0f)
            continue;
        const float grid = seg.type == pg::PathSeg::ARC ? arc_step : step;
        const auto point = [&](float d, float& x, float& y) {
            const float t = d / len;
            if (seg.type == pg::PathSeg::LINE) {
                x = seg.p0.x + (seg.p1.x - seg.p0.x) * t;
                y = seg.p0.y + (seg.p1.y - seg.p0.y) * t;
            } else {
                const float a = seg.start_angle + seg.sweep * t;
                x = seg.center.x + seg.radius * std::cos(a);
                y = seg.center.y + seg.radius * std::sin(a);
            }
        };
        float d = 0.0f;
        float px, py;
        point(0.0f, px, py);
        while (d < len - 1e-4f) {
            const float next =
                std::min(len, (std::floor((s + d) / grid + 1e-4f) + 1.0f) * grid - s);
            float cx, cy;
            point(next, cx, cy);
            fn(InkPiece{px, py, cx, cy, s + (d + next) / 2.0f});
            px = cx;
            py = cy;
            d = next;
        }
        s += len;
    }
}

} // namespace

void paint_filament_ink(lv_layer_t* layer, const pg::FilamentPath& path, float s0, int32_t bore_w,
                        int32_t gauge, const FilamentInk& ink) {
    if (!ink.multi() || path.count <= 0 || bore_w <= 0)
        return;
    const float period = ink_period(gauge);
    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.opa = LV_OPA_COVER;

    if (ink.mode == InkMode::Gradient) {
        dsc.width = bore_w;
        // Each step's round end fills the wedge at a bend; the next step's square start
        // repaints what that cap reached, so every row keeps its own step's color.
        dsc.round_start = 0;
        dsc.round_end = 1;
        // A piece moves the color by an eighth of the way to the next ink at most.
        for_each_ink_piece(path, s0, std::max(2.0f, period / 8.0f), 3.0f, [&](const InkPiece& p) {
            dsc.color = lv_color_hex(ink_gradient_rgb(ink, p.s_mid, period));
            dsc.p1.x = p.x0;
            dsc.p1.y = p.y0;
            dsc.p2.x = p.x1;
            dsc.p2.y = p.y1;
            lv_draw_line(layer, &dsc);
        });
        return;
    }

    // Coaxial: a piece is short enough that the turn moves the strips a third of a pixel at most.
    dsc.round_start = 0;
    dsc.round_end = 0;
    const float step = std::max(2.0f, period / (3.0f * (float)bore_w));
    for_each_ink_piece(path, s0, step, 3.0f, [&](const InkPiece& p) {
        const float dx = p.x1 - p.x0, dy = p.y1 - p.y0;
        const float len = std::sqrt(dx * dx + dy * dy);
        if (len <= 0.0f)
            return;
        const float nx = -dy / len, ny = dx / len;
        // One column at a time, its color blended from the bands it covers; neighbors of one
        // color share a line, and the first color is already the bore's fill.
        for (int32_t x = 0; x < bore_w;) {
            const uint32_t rgb = ink_coaxial_rgb(ink, x, bore_w, p.s_mid, period);
            int32_t e = x;
            while (e + 1 < bore_w && ink_coaxial_rgb(ink, e + 1, bore_w, p.s_mid, period) == rgb)
                ++e;
            if (rgb != ink.rgb[0]) {
                const float u = (float)x + (float)(e - x + 1) / 2.0f - (float)bore_w / 2.0f;
                dsc.color = lv_color_hex(rgb);
                dsc.width = e - x + 1;
                dsc.p1.x = p.x0 + nx * u;
                dsc.p1.y = p.y0 + ny * u;
                dsc.p2.x = p.x1 + nx * u;
                dsc.p2.y = p.y1 + ny * u;
                lv_draw_line(layer, &dsc);
            }
            x = e + 1;
        }
    });
}

// One layer's passes. The halo bands are opaque, pre-blended against the
// background, so stroke_path round-joins every chord without double-blending.
int build_passes(const LaneStyle& style, TubeLayer layer, TubePass* out, bool simple) {
    switch (layer) {
    case TubeLayer::Halo:
        if (!style.halo || simple)
            return 0;
        out[0] = {tube_blend(style.bg, style.wall, kHaloOuterMix), style.width + kHaloWidthExtra,
                  LV_OPA_COVER};
        out[1] = {tube_blend(style.bg, style.wall, kHaloInnerMix), style.width + kHaloInnerExtra,
                  LV_OPA_COVER};
        return 2;
    case TubeLayer::Wall:
        out[0] = {style.wall, style.width, LV_OPA_COVER};
        return 1;
    case TubeLayer::Bore:
        out[0] = {style.bore, LV_MAX(1, style.width - 2), LV_OPA_COVER};
        return 1;
    }
    return 0;
}

LaneStyle lane_style(bool has_filament, bool active, lv_color_t fill, lv_color_t idle_wall,
                     lv_color_t accent, lv_color_t bg, int32_t gauge) {
    const bool on_route = has_filament && active;
    return {on_route ? accent : idle_wall, has_filament ? fill : bg, bg, gauge, on_route};
}

int lane_passes(const LaneStyle& style, TubePass* out, bool simple) {
    int n = build_passes(style, TubeLayer::Halo, out, simple);
    n += build_passes(style, TubeLayer::Wall, out + n, simple);
    n += build_passes(style, TubeLayer::Bore, out + n, simple);
    return n;
}

lv_color_t tube_accent() {
    lv_color_t primary = theme_manager_get_color("primary");
    return theme_manager_is_dark_mode() ? primary : tube_lighten(primary, 90);
}

void draw_flow_chevrons(lv_layer_t* layer, const pg::FilamentPath& path,
                        const pg::ChevronSize& size, float phase, bool reverse, lv_color_t color,
                        lv_opa_t opa, const bool* seg_shown, const pg::PathBox* avoid,
                        int n_avoid) {
    constexpr int kMaxChevrons = 48;
    pg::Chevron chevrons[kMaxChevrons];
    const int n = pg::chevrons_along(path, size, phase, reverse, chevrons, kMaxChevrons, seg_shown);
    if (n <= 0)
        return;

    lv_draw_line_dsc_t dsc;
    lv_draw_line_dsc_init(&dsc);
    dsc.color = color;
    dsc.opa = opa;
    dsc.width = static_cast<int32_t>(size.stroke);
    dsc.round_start = 1;
    dsc.round_end = 1;
    for (int i = 0; i < n; ++i) {
        const pg::Chevron& c = chevrons[i];
        bool covered = false;
        for (int b = 0; b < n_avoid && !covered; ++b)
            covered = pg::chevron_overlaps(c, avoid[b], size.stroke);
        if (covered)
            continue;
        dsc.p1.x = c.left.x;
        dsc.p1.y = c.left.y;
        dsc.p2.x = c.tip.x;
        dsc.p2.y = c.tip.y;
        lv_draw_line(layer, &dsc);
        dsc.p1.x = c.right.x;
        dsc.p1.y = c.right.y;
        lv_draw_line(layer, &dsc);
    }
}

} // namespace ui
} // namespace helix
