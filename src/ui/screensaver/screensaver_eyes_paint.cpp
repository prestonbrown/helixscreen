// SPDX-License-Identifier: GPL-3.0-or-later

#include "screensaver_eyes_internal.h"
#include "screensaver_pixel_writer.h"

namespace helix::ui {

using screensaver::random_below;
using screensaver::random_between;
using screensaver::random_int;
using screensaver::smoothstep01;
using screensaver::unit_random;

float EyesSim::field_at(APt c, float px, float py) const {
    const int32_t i = static_cast<int32_t>(std::floor(px)) - (static_cast<int32_t>(c.x) - fw_);
    const int32_t j = static_cast<int32_t>(std::floor(py)) - (static_cast<int32_t>(c.y) - fh_);
    if (i < 0 || j < 0 || i >= 2 * fw_ || j >= 2 * fh_) {
        return 16.0f;
    }
    return static_cast<float>(field_[static_cast<size_t>(j) * static_cast<size_t>(2 * fw_) +
                                     static_cast<size_t>(i)]) /
           kFieldUnit;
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
    const float rx = s.rx * r;
    const float ry = s.ry * r;
    const auto f = [&](float x, float y) { return field_at(c, x, y); };
    const float sx1 = c.x - static_cast<float>(fw_);
    const float sx2 = c.x + static_cast<float>(fw_) - 1.0f;
    const float sy1 = c.y - static_cast<float>(fh_);
    const float sy2 = c.y + static_cast<float>(fh_) - 1.0f;

    p.field(sx1, sy1, sx2, sy2, s.glossy ? kGlossBody : kSclera, f);
    if (eye_shape_is_glyph(s.shape)) {
        // A glyph is its shape alone, outlined.
        p.field(sx1, sy1, sx2, sy2, kInk,
                [&](float x, float y) { return std::fabs(f(x, y)) - ow * 0.5f; });
        return;
    }

    // Iris, pupil and highlights, clipped to the shape.
    const APt pc = look.pupil;
    const auto disc_in_eye = [&](APt at, float rad, Rgb color) {
        p.field(at.x - rad, at.y - rad, at.x + rad, at.y + rad, color, [&](float x, float y) {
            return std::max(len2(x - at.x, y - at.y) - rad, f(x, y));
        });
    };
    if (s.iris_r > 0.0f) {
        const float ir = s.iris_r * r;
        const float rim = std::max(1.5f, 0.12f * ir);
        disc_in_eye(pc, ir, s.iris);
        p.field(pc.x - ir, pc.y - ir, pc.x + ir, pc.y + ir, scale_rgb_by(s.iris, 0.62f),
                [&](float x, float y) {
                    const float dist = len2(x - pc.x, y - pc.y);
                    return std::max(std::fabs(dist - (ir - rim * 0.5f)) - rim * 0.5f, f(x, y));
                });
    }
    if (s.pupil_r > 0.0f) {
        const float pr = s.pupil_r * r;
        const auto pupil = [&](float x, float y) {
            return eyes_pupil_distance(s, r, x - pc.x, y - pc.y, d.pupil_ms);
        };
        switch (s.pupil_kind) {
        case EyesPupil::HEART: {
            // A red heart with an ink rim.
            const float rim = std::max(1.2f, 0.07f * pr);
            p.field(pc.x - pr, pc.y - pr, pc.x + pr, pc.y + pr, kHeart,
                    [&](float x, float y) { return std::max(pupil(x, y), f(x, y)); });
            p.field(pc.x - pr, pc.y - pr, pc.x + pr, pc.y + pr, kInk, [&](float x, float y) {
                return std::max(std::fabs(pupil(x, y)) - rim * 0.5f, f(x, y));
            });
            break;
        }
        case EyesPupil::SPIRAL:
        case EyesPupil::DISC:
        default:
            p.field(pc.x - pr, pc.y - pr, pc.x + pr, pc.y + pr, kInk,
                    [&](float x, float y) { return std::max(pupil(x, y), f(x, y)); });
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
    const float half_w = static_cast<float>(fw_);
    const float u_lo = std::min({lid.upper_y(-half_w), lid.upper_y(0.0f), lid.upper_y(half_w)});
    const float u_hi = std::max({lid.upper_y(-half_w), lid.upper_y(0.0f), lid.upper_y(half_w)});
    const auto du = [&](float x, float y) { return lid.upper_d(x - c.x, y - c.y); };
    const auto dl = [&](float x, float y) { return lid.lower_d(x - c.x, y - c.y); };
    if (c.y + u_hi + lw > sy1) {
        p.field(sx1, sy1, sx2, c.y + u_hi + 1.0f, lid_color,
                [&](float x, float y) { return std::max(f(x, y), du(x, y)); });
        p.field(sx1, c.y + u_lo - lw, sx2, c.y + u_hi + lw, kInk, [&](float x, float y) {
            return std::max(std::fabs(du(x, y)) - lw * 0.5f, f(x, y));
        });
    }
    const float l_lo = lid.lower_y(0.0f);
    if (c.y + l_lo - lw < sy2) {
        p.field(sx1, c.y + l_lo - 1.0f, sx2, sy2, lid_color,
                [&](float x, float y) { return std::max(f(x, y), dl(x, y)); });
        p.field(sx1, c.y + l_lo - lw, sx2, sy2, kInk, [&](float x, float y) {
            return std::max(std::fabs(dl(x, y)) - lw * 0.5f, f(x, y));
        });
    }

    // The outline over everything inside it.
    const float rim_w = s.glossy ? ow * 0.8f : ow;
    p.field(sx1, sy1, sx2, sy2, s.glossy ? kSclera : kInk,
            [&](float x, float y) { return std::fabs(f(x, y)) - rim_w * 0.5f; });

    if (look.tear > 0.0f) {
        // A drop from the lower lid's outer end down the cheek, its top drawn out to a point.
        const float rd = 0.12f * r;
        const APt t{c.x - inner * 0.45f * rx, c.y + 0.7f * ry + look.tear * (0.3f * ry + 0.5f * r)};
        p.field(t.x - rd, t.y - rd / 0.5f, t.x + rd, t.y + rd, kTear, [&](float x, float y) {
            const float dy = y - t.y;
            return len2(x - t.x, dy < 0.0f ? dy * 0.5f : dy) - rd;
        });
        p.disc({t.x - 0.35f * rd, t.y - 0.1f * rd}, 0.28f * rd, kHighlight);
    }

    if (s.lashes) {
        for (int i = 0; i < 3; i++) {
            const float x = static_cast<float>(i - 1) * 0.5f * rx;
            const float root_y =
                std::max(lid.upper_y(x), lash_top_[static_cast<size_t>(i)]) - ow * 0.5f - 0.06f * r;
            const float lean = static_cast<float>(i - 1) * 0.45f;
            const float n = len2(lean, 1.0f);
            const APt root{c.x + x, c.y + root_y};
            const APt tip{root.x + lean / n * 0.24f * r, root.y - 0.24f * r / n};
            p.segment(root, tip, 0.075f * r, kHair, true);
        }
    }

    if (s.brows) {
        const EyesPose& pose = look.pose;
        const float base = c.y - ry - 0.3f * r - pose.brow_raise * 0.16f * r;
        const float half = 0.72f * rx;
        const APt outer{c.x - inner * half, base - pose.brow_tilt * 0.14f * r};
        const APt in{c.x + inner * half, base + pose.brow_tilt * 0.14f * r};
        const APt ctl{c.x, base - 0.14f * r};
        APt prev = outer;
        for (int k = 1; k <= 4; k++) {
            const float t = static_cast<float>(k) / 4.0f;
            const float a = (1.0f - t) * (1.0f - t);
            const float b = 2.0f * (1.0f - t) * t;
            const float cc = t * t;
            const APt pt{a * outer.x + b * ctl.x + cc * in.x, a * outer.y + b * ctl.y + cc * in.y};
            p.segment(prev, pt, 0.1f * r, kHair, true);
            prev = pt;
        }
    }
}

} // namespace helix::ui
